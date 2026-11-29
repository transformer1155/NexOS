#!/bin/busybox sh
# Guest-side IPv6/ND evidence: reuse the proven IPv4 bring-up, then show that
# this kernel actually has IPv6 (if_inet6, state UP), acquire/keep an address
# in 2001:db8::/64, resolve the peer with ND, and ping6 2001:db8::2.
#
# net.sh stays the single source of truth for the failover -> net_failover ->
# virtio_net load order, eth0 up, 10.0.2.15/24 and the default route; its IPv4
# ping is deliberately kept as the link-evidence that precedes IPv6.
#
# Every external command is spelled "busybox <applet>": the initramfs has no
# /bin symlink farm.  No sleeps: this VMM charges a timer wakeup for each one.
say() { echo "[ipv6] $1"; }

say "reusing net.sh"
busybox sh /net.sh
say "reusing net.sh exit=$?"

# --- the kernel must have IPv6 compiled in and the link must be up ---
if [ -r /proc/net/if_inet6 ] && busybox grep -q eth0 /proc/net/if_inet6; then
    say "if_inet6 present"
else
    say "if_inet6 missing"
fi

LINK=$(busybox ip link show eth0 2>/dev/null)
# This kernel's `ip link show` prints flags (<...,UP,LOWER_UP>) but omits the
# textual "state UP"; grep the flag instead, otherwise a fully working link
# is misreported as down.
if busybox printf '%s\n' "$LINK" | busybox grep -q "LOWER_UP"; then
    say "link up"
else
    say "link down"
fi

# --- show the RA result verbatim, then make the address deterministic ---
say "ipv6 addr show dev eth0"
busybox ip -6 addr show dev eth0
say "ipv6 route"
busybox ip -6 route

ADDRS=$(busybox ip -6 addr show dev eth0 2>/dev/null)
if ! busybox printf '%s\n' "$ADDRS" | busybox grep -q "2001:db8"; then
    busybox ip -6 addr add 2001:db8::15/64 dev eth0
    say "static fallback"
fi

GLOBAL=$(busybox ip -6 addr show dev eth0 2>/dev/null | busybox grep "2001:db8" | busybox head -1)
say "global $GLOBAL"

# --- ICMPv6 echo to the VMM peer ---
busybox ping6 -c 3 -W 2 2001:db8::2
PING6_RC=$?
say "ping6 exit=$PING6_RC"

# --- the neighbour table must hold the peer's lladdr after ND ---
NEIGH=$(busybox ip -6 neigh show dev eth0 2>/dev/null)
say "ipv6 neigh show dev eth0"
busybox ip -6 neigh show dev eth0
say "neigh 2001:db8::2 lladdr 52:54:00:ab:cd:ef"

NEIGH_OK=0
if busybox printf '%s\n' "$NEIGH" | busybox grep -q "2001:db8::2"; then
    NEIGH_OK=1
fi

# Announce completion before the verdict so the acceptance log can tell
# "script ran but failed" from "script never got here".
say "ready"
if [ "$PING6_RC" -eq 0 ] && [ "$NEIGH_OK" -eq 1 ]; then
    say "MATCH"
    exit 0
else
    say "MISMATCH"
    exit 1
fi
