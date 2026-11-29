#!/bin/bash
# ============================================================================
#  lx_terminal.sh -- boot the LX guest and TALK to it
# ----------------------------------------------------------------------------
#  A real terminal in front of the guest: you type, the guest runs busybox,
#  you read the answer.  No pre-recorded command block anywhere -- the disk's
#  LXC1 block is empty and every keystroke crosses the VMM's live keyboard
#  (QEMU isa-serial at 0x640 -> socket -> VMM -> guest port 0x620).
#
#    bash tools/lx/lx_terminal.sh            # build the disk and boot
#    bash tools/lx/lx_terminal.sh --no-build # reuse build/lxterm/term_disk.img
#
#  Quit with Ctrl-A then x.  The VMM's own [LX] debug lines go to
#  /tmp/lxterm_serial.log; this terminal shows only the guest console.
# ============================================================================
set -u
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxterm

DISK=build/lxterm/term_disk.img
IMG=build/lxterm/term_vmm.img
SOCK=/tmp/lxterm_kbd.sock
SER=/tmp/lxterm_serial.log
CON=/tmp/lxterm_console.log

if [ ! -w /dev/kvm ]; then
    sudo chmod 666 /dev/kvm 2>/dev/null || true
fi

if [ "${1:-}" != "--no-build" ]; then
    [ -f build/lx/vmlinuz ] || { echo "missing build/lx/vmlinuz"; exit 2; }
    [ -f build/lx/initramfs.cpio ] || bash tools/lx/build_initramfs.sh || exit 2
    cp -f build/os_v2.img "$IMG" || exit 1
    python3 tools/lx/mkdisk.py build/lx/vmlinuz build/lx/initramfs.cpio \
        "$DISK" - || exit 1
fi
[ -f "$DISK" ] || { echo "missing $DISK (run without --no-build)"; exit 2; }

rm -f "$SOCK" "$SER" "$CON"

qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$IMG",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$DISK",cache=writeback,if=ide,index=2 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    -device loader,addr=0x5025,data=1,data-len=1 \
    -chardev "socket,id=lkbd,path=$SOCK,server=on,wait=off" \
    -device isa-serial,iobase=0x640,irq=10,chardev=lkbd \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:$SER" -serial "file:$CON" \
    >/tmp/lxterm_qerr.log 2>&1 &
QPID=$!
trap 'kill -TERM $QPID 2>/dev/null; wait $QPID 2>/dev/null; exit 0' INT TERM

python3 tools/lx/lxterm_relay.py "$SOCK" "$CON"
kill -TERM $QPID 2>/dev/null
wait $QPID 2>/dev/null
echo "[lxterm] qemu stopped"
