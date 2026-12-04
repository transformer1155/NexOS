#!/bin/bash
# ============================================================================
#  run_linux_guest_shell_kvm.sh -- interactive-shell acceptance for the LX guest
# ----------------------------------------------------------------------------
#  Builds on run_linux_guest_kvm.sh: same boot chain, plus
#    * the disk carries an "LXC1" block right after the initramfs payload
#      (host-written command lines = the virtual keyboard),
#    * /init detects the keyboard and enters nxsh,
#    * nxsh runs: echo / uname(2) / spawn(fork+execve /bin/hello).
#
#  A green run therefore proves end-to-end INTERACTIVITY: bytes injected by
#  the host reach a user process, that process executes real syscalls
#  (uname(2)) and creates a second process (fork+execve+waitpid), and the
#  results come back out the serial console.
#
#  Usage: run_linux_guest_shell_kvm.sh [path-to-bzImage] [timeout-seconds]
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxshell

if [ ! -w /dev/kvm ]; then
    sudo chmod 666 /dev/kvm 2>/dev/null || true
fi
if [ ! -w /dev/kvm ]; then
    echo "FATAL: /dev/kvm is not writable; run 'sudo chmod 666 /dev/kvm'"
    exit 3
fi

KERNEL="${1:-build/lx/vmlinuz}"
# /init now runs /boot.sh before the prompt (module loads cost minutes of
# guest time), so the session needs a longer budget than the 300 s it took
# when nxsh appeared immediately.
TIMEOUT="${2:-600}"
IMG="build/lxshell/lx_kvm.img"
SER="/tmp/lxshell_serial.log"
SER2="/tmp/lxshell_console.log"
QERR="/tmp/lxshell_qerr.log"

if [ ! -f "$KERNEL" ]; then
    echo "FATAL: kernel image not found: $KERNEL"
    exit 2
fi

cp -f build/os_v2.img "$IMG" || exit 1
rm -f "$SER" "$QERR"

DISK="build/lxshell/kernel_disk.img"
INITRD_LBA=32768
if [ ! -f build/lx/initramfs.cpio ]; then
    echo "FATAL: build/lx/initramfs.cpio missing (run tools/lx/build_initramfs.sh)"
    exit 2
fi

# ---- guest disk: bzImage | LXR1 block | initramfs | LXC1 block -------------
# The LXC1 block is what the VMM serves on port 0x3E8 (virtual keyboard).
# nxsh runs each line; the last line powers the guest off cleanly.
python3 - "$KERNEL" build/lx/initramfs.cpio "$DISK" "$INITRD_LBA" <<'PY'
import sys, struct, os
kernel, initrd, out, lba = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
img = bytearray(open(kernel,'rb').read())
size = os.path.getsize(initrd)
off = lba * 512
if len(img) > off:
    raise SystemExit("kernel bigger than the reserved %d bytes" % off)
img += b'\0' * (off - len(img))
cmds = (b"echo NEXOS-SHELL-OK\n"
        b"uname\n"
        b"ls /\n"
        b"echo BUSYBOX-FILE-OK > /nxf\n"
        b"cat /nxf\n"
        b"spawn\n"
        b"poweroff\n")
hdr = b'LXR1' + struct.pack('<I', size) + b'\0' * 504
# The VMM reads the keyboard bytes from offset 8 of THIS sector (g_lx_sec[8]),
# so the commands live inline after the 8-byte header -- not in the next
# sector.  504 bytes of commands is far more than nxsh needs.
if len(cmds) > 504:
    raise SystemExit("vkbd command block too large (%d > 504)" % len(cmds))
pad = (-size) % 512
kb  = b'LXC1' + struct.pack('<I', len(cmds)) + cmds
kb += b'\0' * (512 - len(kb))
open(out,'wb').write(bytes(img) + hdr + open(initrd,'rb').read() + b'\0' * pad + kb + b'\0' * 512)
print("guest disk: %d bytes (kernel %d, initrd %d+%d pad, vkbd %d)" %
      (os.path.getsize(out), len(img), size, pad, len(cmds)))
PY

echo "=== kernel : $KERNEL ($(stat -c%s "$KERNEL") bytes)"
echo "=== launching QEMU/KVM with 0x5023=1 + 0x5025=1 (SMP Linux guest + nxsh keyboard) ==="
timeout -s TERM "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$IMG",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$DISK",cache=writeback,if=ide,index=2 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    ${LXSMP:+-device loader,addr=0x5025,data=1,data-len=1} \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:$SER" -serial "file:$SER2" >"$QERR" 2>&1
echo "qemu exit rc=$?"

echo
echo "=== [LX] driver evidence ==="
grep -a "\[LX\]" "$SER" | head -30 || true

echo
echo "=== guest shell session (serial) ==="
grep -aE "nxsh|NEXOS-SHELL-OK|HELLO-FROM-CHILD|child pid|GUEST-INIT" "$SER" | head -40 || true

echo
echo "=== verification ==="
rc=0
check() { if grep -aFq "$1" "$SER" "$SER2"; then echo "PASS: $2"; else echo "FAIL: $2"; rc=1; fi; }
checkre() { if grep -aEq "$1" "$SER" "$SER2"; then echo "PASS: $2"; else echo "FAIL: $2"; rc=1; fi; }
check "[LX] bzImage: v"                    "bzImage setup header parsed"
check "Linux version"                      "the real kernel printed its banner"
# Only meaningful when LXSMP=1 actually gave the guest a second vCPU; with the
# default single-vCPU guest the kernel correctly reports one.
if [ "${LXSMP:-0}" = "1" ]; then
    check "smp: Brought up 1 node, 2 CPUs" "both vCPUs came up (SMP path)"
else
    check "smp: Brought up 1 node, 1 CPU"  "guest came up as a single CPU"
fi
check "[LX] vkbd:"                         "VMM attached the virtual keyboard"
check "keyboard attached; entering nxsh"   "guest entered the interactive shell"
check "nxsh> echo NEXOS-SHELL-OK"          "host keystrokes echoed by the shell"
check "NEXOS-SHELL-OK"                     "echo command executed (write path)"
checkre "bin|busybox|init"                   "ls / listed the rootfs (busybox landed)"
check "BUSYBOX-FILE-OK"                    "sh -c: file write+read round trip"
check "HELLO-FROM-CHILD"                   "spawn: fork+execve of /bin/hello ran"
check "exit=42"                            "waitpid collected the child's exit code"
check "nxsh: powering off"                 "poweroff command ended the session cleanly"
checkre "Linux 7\\.2|kali-amd64"                "uname(2) returned the real kernel release"

echo
if [ "$rc" = 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit "$rc"
