#!/bin/busybox sh
# Network bring-up, done entirely by the guest.
#
# The kernel has no built-in NIC driver either: virtio_net, net_failover and
# failover are all modules, and virtio_net's modinfo lists net_failover as a
# dependency, so the load order below is not optional.
#
# The peer lives in the VMM: it owns 10.0.2.2, answers ARP for it and echoes
# ICMP.  No DHCP server exists, so the address is configured statically --
# which is also the honest description of what this stage implements.
M=/lib/modules/7.2.15+kali-amd64
say() { echo "[net] $1"; }

say "loading failover stack"
busybox insmod $M/failover.ko     || say "failover: $?"
busybox insmod $M/net_failover.ko || say "net_failover: $?"
say "loading virtio_net"
busybox insmod $M/virtio_net.ko   || say "virtio_net: $?"

busybox ip link show eth0 > /dev/null 2>&1 && say "eth0 is present" || say "eth0 missing"
busybox ip link set eth0 up            || say "ip link: $?"
busybox ip addr add 10.0.2.15/24 dev eth0 || say "ip addr: $?"
busybox ip route add default via 10.0.2.2 || say "ip route: $?"
say "link up"

busybox ip addr show eth0 | busybox head -4
say "route table"
busybox ip route
say "neighbours before"
busybox ip neigh
say "dev counters before"
busybox cat /proc/net/dev
say "ping"
busybox ping -c 3 -W 2 10.0.2.2
say "ping exit=$?"
say "dev counters after"
busybox cat /proc/net/dev
say "neighbours after"
busybox ip neigh
say "net ready"
