#!/bin/bash
# ============================================================================
#  run_linux_guest_9p_kvm.sh -- host file share acceptance (virtio-9p)
# ----------------------------------------------------------------------------
#  Proves the guest mounts a REAL 9p filesystem served by the VMM -- not a
#  userspace helper, not a network filesystem:
#
#    host  -> tools/lx/mkmkfs.py builds a share volume and puts files in it
#    guest -> boot.sh sees virtio device id 9, loads netfs/9pnet/9pnet_virtio/9p,
#             then: mount -t 9p -o trans=virtio,version=9p2000.L,ro nexosshare /mnt/share
#    guest -> lists the share, cats a token file, and RUNS a script from it
#
#  The script it runs prints a random token and the guest's own uptime, so
#  "the mount works" cannot be faked by a stale copy in the initramfs: the
#  file only ever existed on the host side volume.
#
#  The share volume is on the primary IDE slave (0x1F0 / drive 0xB0); the
#  secondary channels carry the guest kernel image and the data disk, which
#  is why it could not reuse the MKFS user volume.
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lx9p

if [ ! -w /dev/kvm ]; then sudo chmod 666 /dev/kvm 2>/dev/null || true; fi
if [ ! -w /dev/kvm ]; then echo "FATAL: /dev/kvm not writable"; exit 3; fi

KERNEL="${1:-build/lx/vmlinuz}"
TIMEOUT="${2:-1500}"
VMM="build/lx9p/vmm.img"
GDISK="build/lx9p/guest_disk.img"
DATA="build/lx9p/data.img"
SHARE="build/lx9p/share.img"
TOKEN="SHR$$$(date +%s | tail -c 5)"

[ -f build/lx/initramfs.cpio ] || { echo "FATAL: no initramfs"; exit 2; }

# ---- share volume: MKFS-format, one script + one text file ---------------
rm -f "$SHARE" build/lx9p/seed.sh build/lx9p/seed.txt
cat > build/lx9p/seed.sh <<SEED
echo "SHARE-SCRIPT-RAN token=$TOKEN"
echo "SHARE-SCRIPT-UPTIME \$(busybox cat /proc/uptime)"
SEED
python3 - "$TOKEN" > build/lx9p/seed.txt <<'PY'
import sys
print("SHARE-TEXT-OK token=%s" % sys.argv[1])
print("this file lives on the host share volume, not in the initramfs")
PY
truncate -s 16M "$SHARE" || exit 1
echo "=== share volume:"
python3 tools/lx/mkmkfs.py "$SHARE" build/lx9p/seed.sh build/lx9p/seed.txt || exit 1

# ---- data disk so boot.sh takes its normal path --------------------------
rm -f "$DATA"
truncate -s 8M "$DATA"
mke2fs -q -t ext4 -F -L NX9PDATA "$DATA" || exit 1

cp -f build/os_v2.img "$VMM"
cat > build/lx9p/cmd.txt <<CMD
busybox cat /proc/mounts | busybox grep 9p
busybox ls -l /mnt/share
busybox cat /mnt/share/seed.txt
busybox sh /mnt/share/seed.sh
poweroff
CMD
python3 tools/lx/mkdisk.py "$KERNEL" build/lx/initramfs.cpio "$GDISK" \
        build/lx9p/cmd.txt || exit 1

rm -f /tmp/9p_ser.log /tmp/9p_con.log
echo "=== launching guest (COM1=vmm, COM2=console) ==="
timeout -s KILL "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$VMM",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$SHARE",cache=writeback,if=ide,index=1 \
    -drive format=raw,file="$GDISK",cache=writeback,if=ide,index=2 \
    -drive format=raw,file="$DATA",cache=writeback,if=ide,index=3 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:/tmp/9p_ser.log" \
    -serial "file:/tmp/9p_con.log" >/tmp/9p_qerr.log 2>&1
echo "qemu rc=$?"

# ---- verification --------------------------------------------------------
rc=0
ck() { if grep -aqF "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }

ck /tmp/9p_ser.log "exporting the share volume root as virtio-9p" \
                                              "VMM advertised the 9p device"
ck /tmp/9p_con.log "[boot] virtio-9p device present" \
                                              "guest saw virtio device id 9"
ck /tmp/9p_con.log "[boot] host share mounted on /mnt/share" \
                                              "guest mounted 9p over virtio"
# The kernel's own mount table, not our script's claim:
ck /tmp/9p_con.log "trans=virtio"             "mount used the virtio transport"
ck /tmp/9p_con.log "nexosshare"               "mount entry carries the tag"
ck /tmp/9p_con.log "seed.sh"                  "directory listing shows the host file"
ck /tmp/9p_con.log "SHARE-TEXT-OK token=$TOKEN"  "file content read from the host volume"
ck /tmp/9p_con.log "SHARE-SCRIPT-RAN token=$TOKEN" \
                                              "guest EXECUTED a script straight off the share"
# Protocol-level evidence from the VMM: attach + walk + read really happened.
ck /tmp/9p_ser.log "[LX] 9p op=104"           "server served Tattach"
ck /tmp/9p_ser.log "[LX] 9p op=110"           "server served Twalk"
ck /tmp/9p_ser.log "[LX] 9p Tread fid="       "server served Tread (file bytes)"
ck /tmp/9p_ser.log "[LX] 9p op=40"            "server served Treaddir"

echo
echo "=== VMM 9p trace ==="
grep -a "9p" /tmp/9p_ser.log | head -30
echo
echo "=== guest console (tail) ==="
tail -30 /tmp/9p_con.log
echo
if [ $rc -eq 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit $rc
