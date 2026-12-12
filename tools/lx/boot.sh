#!/bin/busybox sh
# Boot-time bring-up for the guest: mount the pseudo filesystems, load the
# virtio block stack from /lib/modules, and mount the persistent data disk
# on /mnt/data.  Run by /init before it hands the console to nxsh.
#
# Every external command is spelled "busybox <applet>": the initramfs has
# no /bin symlink farm, and busybox sh here is built WITHOUT the standalone
# applet fallback, so a bare "mkdir" is simply "not found".
M=/lib/modules/7.2.15+kali-amd64

stamp() { echo "[boot] $1 t=$(busybox cat /proc/uptime | busybox cut -d" " -f1)"; }

busybox mkdir -p /proc /sys /dev /mnt/data
busybox mount -t proc proc /proc
busybox mount -t sysfs sys /sys
busybox mount -t devtmpfs dev /dev

echo "[boot] kernel $(busybox uname -r)"
# NMI delivery baseline.  Printed right after procfs is mounted so even the
# no-data-disk early-exit path emits it; the nxsh `nmi <vcpu>` builtin prints
# a matching line after the VMM injects, and the two counts are compared.
echo "[boot] NMI baseline:"
busybox cat /proc/interrupts | busybox grep -i "NMI" || echo "[boot] no NMI row"

echo "[boot] insmod virtio_mmio"
busybox insmod $M/virtio_mmio.ko || echo "[boot] virtio_mmio: $?"
stamp "virtio_mmio loaded"
echo "[boot] insmod virtio_blk"
busybox insmod $M/virtio_blk.ko  || echo "[boot] virtio_blk: $?"
echo "[boot] virtio stack loaded"
stamp "virtio stack loaded"

# ---- host file share (virtio-9p, device id 9) -------------------------
# Only pay for the 9p stack (netfs 763K + 9p 218K + 9pnet 232K) when the
# device really exists: the VMM does not advertise it without an MKFS
# volume, and in this nested VMM a megabyte of module text costs minutes of
# guest CPU.  virtio_mmio has already created a virtio device for every
# LNRO0005 window, so the bus is the cheapest place to ask.
have9p=0
for d in /sys/bus/virtio/devices/*; do
    v=$(busybox cat $d/device 2>/dev/null)
    # sysfs prints the id as 0x0009, not 9.
    if [ "$v" = "0x0009" ] || [ "$v" = "9" ]; then have9p=1; fi
done
if [ "$have9p" = "1" ]; then
    echo "[boot] virtio-9p device present; loading the 9p stack"
    busybox insmod $M/netfs.ko        || echo "[boot] netfs: $?"
    busybox insmod $M/9pnet.ko        || echo "[boot] 9pnet: $?"
    busybox insmod $M/9pnet_virtio.ko || echo "[boot] 9pnet_virtio: $?"
    busybox insmod $M/9p.ko           || echo "[boot] 9p: $?"
    stamp "9p stack loaded"
    busybox mkdir -p /mnt/share
    n=0
    sm=0
    # ro on purpose: the export has no write path yet, and telling the VFS
    # up front keeps it from issuing create/write that only end in EROFS.
    while [ $n -lt 4 ]; do
        if busybox mount -t 9p -o trans=virtio,version=9p2000.L,ro,msize=8192 \
                nexosshare /mnt/share; then sm=1; break; fi
        n=$((n+1))
    done
    if [ $sm -eq 1 ] || busybox grep -q " /mnt/share " /proc/mounts 2>/dev/null; then
        echo "[boot] host share mounted on /mnt/share:"
        busybox ls -l /mnt/share
    else
        echo "[boot] mount -t 9p nexosshare /mnt/share FAILED"
    fi
    stamp "share attempted"
else
    echo "[boot] no virtio-9p device; share skipped"
fi

# virtblk_probe() runs add_disk() before insmod can return, so the node is
# already there -- report it, because "the kernel bound a block device" and
# "the mount worked" are two different facts and only the first one proves
# the transport.  `-b` alone is NOT a disk-present test: with no ATA slave
# the VMM reports capacity 0 and virtio_blk still creates /dev/vda (mount
# then fails with EIO).  The sector count from sysfs is the real answer.
CAP=$(busybox cat /sys/block/vda/size 2>/dev/null)
if [ -b /dev/vda ] && [ -n "$CAP" ] && [ "$CAP" != "0" ]; then
    echo "[boot] block device /dev/vda is up ($CAP sectors)"
else
    # No data disk attached: stop here.  Loading jbd2 + ext4 (3.2 MB of
    # modules) costs ~250 guest seconds in this VMM -- measured: 185 of them
    # are ext4.ko alone -- and a session that only wants a shell must not
    # pay for a filesystem it will never use.
    echo "[boot] no data disk attached (/dev/vda capacity [$CAP]); skipping the ext4 stack"
    echo "[boot] ready"
    exit 0
fi

echo "[boot] insmod jbd2"
busybox insmod $M/jbd2.ko    || echo "[boot] jbd2: $?"
busybox insmod $M/mbcache.ko || echo "[boot] mbcache: $?"
busybox insmod $M/crc16.ko   || echo "[boot] crc16: $?"
stamp "jbd2 stack loaded"
echo "[boot] insmod ext4"
busybox insmod $M/ext4.ko    || echo "[boot] ext4: $?"
echo "[boot] filesystem stack loaded"
stamp "stacks up"

# No sleeps: a guest sleep costs a timer wakeup, and timer wakeups in this
# nested VMM are the expensive path.  Retry the mount instead -- a mount of
# a disk that is not there yet fails immediately, which is free.
n=0
mounted=0
while [ $n -lt 4 ]; do
    if busybox mount -t ext4 /dev/vda /mnt/data; then mounted=1; break; fi
    n=$((n+1))
done
# Verify against /proc/mounts as well: `mount` can report success for a
# mount that the VFS then rejects, and busybox `mountpoint -q` compares
# device ids, which is not reliable for the initramfs root.
if busybox grep -q " /mnt/data " /proc/mounts 2>/dev/null; then mounted=1; fi

stamp "mount attempted"
if [ $mounted -eq 1 ]; then
    echo "[boot] persistent store mounted at /mnt/data:"
    busybox ls /mnt/data
else
    echo "[boot] mount /dev/vda on /mnt/data failed"
    busybox ls /dev
fi
# Where the device interrupt landed, and how many times it fired.  A zero
# here on a machine that has /dev/vda is the signature of a lost interrupt.
busybox grep -i "virtio0" /proc/interrupts
# Readiness marker for the operator-side drivers: everything that injects
# keystrokes must wait for this, not for "entering nxsh" -- bring-up runs
# between those two lines and takes minutes.
echo "[boot] ready"
