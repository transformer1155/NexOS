#!/bin/bash
# ============================================================================
#  run_linux_guest_term_kvm.sh -- LIVE keyboard acceptance for the LX guest
# ----------------------------------------------------------------------------
#  The shell acceptance (run_linux_guest_shell_kvm.sh) proves interactivity
#  with a command block baked into the disk: the guest runs a fixed script.
#  This run proves something stronger -- a TERMINAL:
#
#    * the disk carries an EMPTY keyboard block (zero pre-typed bytes),
#    * the VMM attaches a QEMU isa-serial at 0x640 (nothing the guest
#      probes for) whose chardev is a unix socket,
#    * lxterm_drive.py types each command only AFTER the guest is already
#      sitting at its prompt, and every command contains a value chosen at
#      run time (e.g. `echo CALC-$((371+842))`), so nothing can be
#      pre-recorded,
#    * the results come back out the guest console and are asserted.
#
#  Green here means a human (or a script) can type at the running guest and
#  read the answer -- the "usable" half of "bootable -> usable".
#
#  Usage: run_linux_guest_term_kvm.sh [path-to-bzImage] [timeout-seconds]
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxterm

if [ ! -w /dev/kvm ]; then
    sudo chmod 666 /dev/kvm 2>/dev/null || true
fi
if [ ! -w /dev/kvm ]; then
    echo "FATAL: /dev/kvm is not writable; run 'sudo chmod 666 /dev/kvm'"
    exit 3
fi

KERNEL="${1:-build/lx/vmlinuz}"
TIMEOUT="${2:-1200}"
IMG="build/lxterm/lx_kvm.img"
DISK="build/lxterm/kernel_disk.img"
INITRD_LBA=32768

if [ ! -f "$KERNEL" ]; then echo "FATAL: kernel not found: $KERNEL"; exit 2; fi
if [ ! -f build/lx/initramfs.cpio ]; then
    echo "FATAL: build/lx/initramfs.cpio missing (run tools/lx/build_initramfs.sh)"
    exit 2
fi

cp -f build/os_v2.img "$IMG" || exit 1

# ---- guest disk: bzImage | LXR1 | initramfs | LXC1 (EMPTY command block) ---
python3 - "$KERNEL" build/lx/initramfs.cpio "$DISK" "$INITRD_LBA" <<'PY'
import sys, struct, os
kernel, initrd, out, lba = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
img = bytearray(open(kernel,'rb').read())
size = os.path.getsize(initrd)
off = lba * 512
if len(img) > off:
    raise SystemExit("kernel bigger than the reserved %d bytes" % off)
img += b'\0' * (off - len(img))
hdr = b'LXR1' + struct.pack('<I', size) + b'\0' * 504
# LXC1 with size 0: the block EXISTS (so the VMM's vkbd path is enabled)
# but it holds not a single keystroke.  Every byte nxsh sees is typed live.
kb  = b'LXC1' + struct.pack('<I', 0) + b'\0' * 504
pad = (-size) % 512
open(out,'wb').write(bytes(img) + hdr + open(initrd,'rb').read() + b'\0' * pad + kb + b'\0' * 512)
print("guest disk: %d bytes (kernel %d, initrd %d, EMPTY vkbd block)" %
      (os.path.getsize(out), len(img), size))
PY

echo "=== kernel : $KERNEL ($(stat -c%s "$KERNEL") bytes)"
echo "=== launching QEMU/KVM: 0x5023=1 + 0x5025=1, live kbd on isa-serial 0x640 ==="
LXTERM_TIMEOUT="$TIMEOUT" timeout -s KILL $((TIMEOUT + 60)) \
    python3 tools/verify/lxterm_drive.py \
        "$IMG" /tmp/lxterm_kbd.sock /tmp/lxterm_serial.log \
        /tmp/lxterm_console.log "$DISK"
rc=$?
echo "driver rc=$rc"
exit $rc
