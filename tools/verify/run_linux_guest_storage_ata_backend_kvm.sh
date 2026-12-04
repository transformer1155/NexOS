#!/bin/bash
# ============================================================================
#  run_linux_guest_storage_ata_backend_kvm.sh -- configured ATA window
# ----------------------------------------------------------------------------
#  Stage 21C acceptance.  Same two-boot persistence proof as the base storage
#  script, but the guest's virtio-blk device is backed by a CONFIGURED LBA
#  window (LXBLK01) on the ATA secondary slave rather than the whole disk.
#
#  The raw image is deliberately 512 B LARGER than the configured window:
#    raw IDENTIFY  = 16385 sectors
#    LXBLK01       = 16384 sectors (start=0)
#  so if the guest still enumerated 16385 it would mean the config was
#  ignored.  The VMM log and the guest's own [vda] printk must both say
#  16384.  A corrupt-magic negative case is run separately by team-lead.
# ============================================================================
# ----------------------------------------------------------------------------
#  Proves the guest itself brings up a real block device and mounts a real
#  filesystem, and that what it writes survives a power cycle:
#
#    boot #1  -> /boot.sh loads virtio_mmio + virtio_blk + ext4, waits for
#                /dev/vda, mounts it on /mnt/data, then nxsh writes a file
#                whose name carries a RANDOM token and powers off,
#    boot #2  -> same disk image, no host-side file injection: the guest
#                mounts it again and must find that exact file with that
#                exact content.
#
#  The kernel has no built-in block driver (/proc/devices shows only
#  259 blkext) and no PCI bus, so the device is virtio-mmio at C0200000 on
#  GSI 5, backed by the host's ATA secondary slave -- QEMU writes through to
#  the image file, which is why the data is still there in boot #2.
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxstor

if [ ! -w /dev/kvm ]; then sudo chmod 666 /dev/kvm 2>/dev/null || true; fi
if [ ! -w /dev/kvm ]; then echo "FATAL: /dev/kvm not writable"; exit 3; fi

KERNEL="${1:-build/lx/vmlinuz}"
# One boot reaches user space at ~10 guest seconds but needs ~320 more to
# insmod six modules and mount the disk, and guest time here advances at
# roughly 0.55x wall time.  900 s was measured to be just short.
TIMEOUT="${2:-1500}"
VMM="build/lxstor/vmm.img"
GDISK="build/lxstor/guest_disk.img"
DATA="build/lxstor/persist.img"
TOKEN="TOK$$$(date +%s | tail -c 5)"

[ -f build/lx/initramfs.cpio ] || { echo "FATAL: no initramfs"; exit 2; }

# ---- configured LBA window: 16384 sectors, raw disk 512 B larger --------
# mkdisk.py reads these when it builds GDISK and writes the LXBLK01 sector.
export LXBLK_SECTORS=16384
export LXBLK_START_LBA=0
export LXBLK_IO_BASE=0x170
export LXBLK_DRIVE=0xF0
export LXBLK_FLAGS=0

# ---- data disk: ext4 in the first 8 MiB, +1 trailing sector --------------
# The trailing sector makes the raw ATA IDENTIFY report 16385 sectors, while
# LXBLK01 tells the guest only 16384.  If the config is ignored the guest's
# [vda] printk will say 16385 and the assertion below will catch it.
rm -f "$DATA"
truncate -s 8M "$DATA" || exit 1
mke2fs -q -t ext4 -F -L NEXDATA "$DATA" || { echo "FATAL: mke2fs failed"; exit 1; }
truncate -s $((8*1024*1024+512)) "$DATA" || exit 1
echo "=== data disk: $(stat -c%s "$DATA") bytes, ext4 with 1 trailing sector (raw IDENTIFY=16385)"

boot() {   # $1 = commands file, $2 = tag
    local cmds="$1" tag="$2"
    cp -f build/os_v2.img "$VMM"
    python3 tools/lx/mkdisk.py "$KERNEL" build/lx/initramfs.cpio "$GDISK" "$cmds" || exit 1
    rm -f "/tmp/stor_ser_$tag.log" "/tmp/stor_con_$tag.log"
    timeout -s KILL "$TIMEOUT" qemu-system-x86_64 \
        -enable-kvm -cpu host \
        -drive format=raw,file="$VMM",cache=writeback,if=ide,index=0 \
        -drive format=raw,file="$GDISK",cache=writeback,if=ide,index=2 \
        -drive format=raw,file="$DATA",cache=writeback,if=ide,index=3 \
        -device loader,addr=0x5023,data=1,data-len=1 \
        ${LXSMP:+-device loader,addr=0x5025,data=1,data-len=1} \
        -device isa-debug-exit,iobase=0x501,iosize=0x04 \
        -m 2048 -display none -no-reboot \
        -serial "file:/tmp/stor_ser_$tag.log" \
        -serial "file:/tmp/stor_con_$tag.log" >/tmp/stor_qerr_$tag.log 2>&1
    echo "boot[$tag] qemu rc=$?"
}

# ---- boot #1: mount, write, power off ------------------------------------
cat > build/lxstor/cmd1.txt <<C1
busybox ls /mnt/data
busybox sh -c 'echo $TOKEN > /mnt/data/persist.txt'
busybox cat /mnt/data/persist.txt
poweroff
C1
echo "=== boot #1 (write $TOKEN)"
boot build/lxstor/cmd1.txt 1

# Host-side ground truth, sampled now -- before boot #2 touches the disk at
# all, so nothing the second guest does can explain the bytes away.
ON_DISK=$(debugfs -R 'cat /persist.txt' "$DATA" 2>/dev/null | head -1)
SIZE_ON_DISK=$(debugfs -R 'stat /persist.txt' "$DATA" 2>/dev/null |
               sed -n 's/^Size: \([0-9]*\).*/\1/p')
echo "=== raw image after boot #1: size=[$SIZE_ON_DISK] content=[$ON_DISK]"

# ---- boot #2: no writes from the host, read it back ----------------------
cat > build/lxstor/cmd2.txt <<C2
busybox ls /mnt/data
busybox cat /mnt/data/persist.txt
poweroff
C2
echo "=== boot #2 (read back)"
boot build/lxstor/cmd2.txt 2

# ---- verification --------------------------------------------------------
rc=0
ck() { if grep -aqF "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }

ck /tmp/stor_ser_1.log "data disk: present"            "VMM found the data disk on the ATA slave"
ck /tmp/stor_ser_1.log "virtio-mmio 0xC0200000"        "VMM exported it as virtio-mmio"
# Stage 21C: the window came from the LXBLK01 config, NOT from raw IDENTIFY.
ck /tmp/stor_ser_1.log "LXBLK01: start=0 sectors=16384" \
                                                       "VMM consumed the LXBLK01 window"
ck /tmp/stor_ser_1.log "LXBLK01 raw IDENTIFY=16385" \
                                                       "configured capacity differs from raw disk"
ck /tmp/stor_con_1.log "[boot] block device /dev/vda"  "guest kernel bound virtio_blk (/dev/vda)"
# Stronger form of the same fact, from the guest kernel's own printk rather
# than from our boot script: it can only say this if it really read the
# capacity over the virtqueue.
ck /tmp/stor_ser_1.log "[vda] 16384 512-byte logical blocks" \
                                                       "guest kernel enumerated 16384 sectors"
ck /tmp/stor_con_1.log "persistent store mounted"      "guest mounted ext4 itself"
ck /tmp/stor_con_1.log "$TOKEN"                        "boot #1 wrote the token"
ck /tmp/stor_con_2.log "persistent store mounted"      "boot #2 mounted the same disk"
ck /tmp/stor_con_2.log "$TOKEN"                        "boot #2 read back what boot #1 wrote"

# Host-side ground truth: read the raw image with debugfs, so "it persisted"
# does not rest on anything the guest says about itself.  Without the sync()
# in the shutdown path this is what fails -- the page cache is dropped by
# reboot(2) and only the file's (empty) inode reaches the disk.
if [ "$ON_DISK" = "$TOKEN" ]; then
    echo "PASS: the bytes are on the host image itself (debugfs says [$ON_DISK])"
else
    echo "FAIL: host image holds [$ON_DISK], expected [$TOKEN]"; rc=1
fi

echo
echo "=== boot #1 console (tail) ==="
tail -25 /tmp/stor_con_1.log
echo
echo "=== boot #2 console (tail) ==="
tail -15 /tmp/stor_con_2.log
echo
if [ $rc -eq 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit $rc
