#!/bin/bash
# Build the guest's initramfs: a static /init (+ /bin/hello) as newc cpio.
# Requires a host compiler with static libc (gcc + libc6-dev).
set -e
cd /mnt/e/NexOS/NexOS
mkdir -p build/lx
gcc -static -Os -o build/lx/init tools/lx/init.c
gcc -static -Os -o build/lx/hello tools/lx/hello.c
# BusyBox nc in this image has no -u (verified with --help), and no other
# applet can send a datagram to an arbitrary port.  Emit a tiny static UDP
# echo client so the guest can prove the VMM's 10.0.2.2:7 echo path with
# real packets.  Kept inline so the guest sources stay shell + busybox.
cat > build/lx/udp_echo.c <<'CEOF'
/* Minimal UDP echo probe: /udp_echo <ip> <port> <local-port> < payload
 * Reads stdin, sends one UDP datagram, waits up to 2 s and writes the
 * echoed bytes to stdout. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    struct sockaddr_in peer, local;
    struct timeval tv;
    fd_set fds;
    char buf[4096];
    socklen_t len;
    ssize_t n;
    size_t used = 0;
    int fd, port, lport;

    if (argc != 4)
        return 2;
    port = atoi(argv[2]);
    lport = atoi(argv[3]);
    while (used < sizeof(buf)) {
        n = read(0, buf + used, sizeof(buf) - used);
        if (n <= 0)
            break;
        used += (size_t)n;
    }
    if (used == 0)
        return 3;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return 4;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons((unsigned short)lport);
    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0)
        return 5;
    memset(&peer, 0, sizeof(peer));
    peer.sin_family = AF_INET;
    peer.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, argv[1], &peer.sin_addr) != 1)
        return 6;
    if (sendto(fd, buf, used, 0, (struct sockaddr *)&peer, sizeof(peer))
        != (ssize_t)used)
        return 7;

    tv.tv_sec = 2;
    tv.tv_usec = 0;
    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    if (select(fd + 1, &fds, NULL, NULL, &tv) <= 0)
        return 8;
    len = sizeof(local);
    n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&local, &len);
    if (n <= 0)
        return 9;
    if (write(1, buf, (size_t)n) != n)
        return 10;
    close(fd);
    return 0;
}
CEOF
gcc -static -Os -o build/lx/udp_echo build/lx/udp_echo.c
# The guest kernel has no built-in block driver; the virtio-mmio stack and
# ext4 come from the distro's own modules (vermagic must match exactly).
# The 9p set is the host-share stack: netfs -> 9pnet -> 9pnet_virtio -> 9p.
MODS=""
for m in virtio_mmio virtio_blk jbd2 mbcache crc16 ext4 \
         failover net_failover virtio_net \
         netfs 9pnet 9pnet_virtio 9p; do
    MODS="$MODS tools/lx/modules/$m.ko:/lib/modules/7.2.15+kali-amd64/$m.ko"
done
python3 tools/lx/mk_initramfs.py build/lx/init build/lx/initramfs.cpio \
    build/lx/hello:/bin/hello tools/lx/busybox/busybox:/bin/busybox \
    tools/lx/boot.sh:/boot.sh tools/lx/net.sh:/net.sh \
    tools/lx/tcp.sh:/tcp.sh tools/lx/ipv6.sh:/ipv6.sh \
    tools/lx/udp.sh:/udp.sh tools/lx/udhcpc.script:/udhcpc.script \
    tools/lx/resolv.conf:/etc/resolv.conf \
    build/lx/udp_echo:/udp_echo $MODS
# Fail loudly if the cpio is somehow stale: the acceptance runs boot exactly
# this file, and a silent stale init costs hours of phantom debugging.
[ -n "$(find build/lx/initramfs.cpio -newer tools/lx/init.c)" ] || {
    echo "FATAL: initramfs.cpio older than init.c -- build did not run"; exit 5; }
ls -l build/lx/initramfs.cpio
