#!/bin/bash
# ============================================================================
#  run_linux_guest_nmi_kvm.sh -- end-to-end VMM NMI injection acceptance
# ----------------------------------------------------------------------------
#  Hard evidence, three independent layers:
#    1. VMM host command path: `lxinject nmi <vcpu>` latches nmi_pending and
#       arms VMCB EVENTINJ(type=NMI) before the target's next VMRUN.
#    2. Guest-side observation: nxsh's `nmi <vcpu>` builtin prints
#       /proc/interrupts NMI row before and after the injection request.
#       Both samples are produced by the real guest kernel, over the same
#       virtual console the rest of the acceptance suite reads.
#    3. VMM counters: the run's final `[LX]` dump reports nmi_cmd / nmi_inj /
#       nmi_exit.  With `lxinject intercept on` before launch, every NMI the
#       CPU presents becomes #VMEXIT(exit=1) and nmi_exit increments instead.
#
#  The guest triggers through port 0x624 so the comparison instants are
#  deterministic -- the OUT is itself a #VMEXIT, so the VMM knows exactly
#  when to arm EVENTINJ and no host-side sleep race exists.
#
#  Usage: run_linux_guest_nmi_kvm.sh [kernel] [timeout-seconds]
#  Optional env: NMI_INTERCEPT=1 -> boot with QEMU flag 0x502A=1, which sets
#    VMCB INTERCEPT_NMI (word3 bit 1, observed W3=0x99800002).  Measured
#    behaviour on AMD SVM: an NMI delivered through VMCB EVENTINJ BYPASSES
#    INTERCEPT_NMI -- the bit intercepts physical external NMIs, while an
#    injected event is consumed by the guest IDT at VMRUN entry.  So the
#    guest count still increases and nmi_exit stays 0; the extra proof in
#    this mode is that the intercept bit really was present in the VMCB
#    (logged as "VMCB intercept W3=0x...2").  Claiming a #VMEXIT here would
#    be wrong -- do not invert the count criterion.
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxnmi

if [ ! -w /dev/kvm ]; then
    sudo chmod 666 /dev/kvm 2>/dev/null || true
fi
if [ ! -w /dev/kvm ]; then
    echo "FATAL: /dev/kvm is not writable"
    exit 3
fi

KERNEL="${1:-build/lx/vmlinuz}"
TIMEOUT="${2:-900}"
INTERCEPT="${NMI_INTERCEPT:-0}"
IMG="build/lxnmi/lx_kvm.img"
SER="/tmp/lxnmi_serial.log"
SER2="/tmp/lxnmi_console.log"
QERR="/tmp/lxnmi_qerr.log"

[ -f "$KERNEL" ] || { echo "FATAL: kernel image missing: $KERNEL"; exit 2; }
[ -f build/lx/initramfs.cpio ] || { echo "FATAL: initramfs.cpio missing"; exit 2; }

cp -f build/os_v2.img "$IMG" || exit 1
rm -f "$SER" "$SER2" "$QERR"

DISK="build/lxnmi/kernel_disk.img"
INITRD_LBA=32768

# kernel | LXR1 | initramfs | LXC1(host-injected nxsh commands)
python3 - "$KERNEL" build/lx/initramfs.cpio "$DISK" "$INITRD_LBA" <<'PY'
import sys, struct, os
kernel, initrd, out, lba = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
img = bytearray(open(kernel, 'rb').read())
size = os.path.getsize(initrd)
off = lba * 512
if len(img) > off:
    raise SystemExit("kernel bigger than the reserved %d bytes" % off)
img += b'\0' * (off - len(img))
# The first NMI goes to vCPU0 (BSP); the second to vCPU1 when SMP is enabled.
# Each `nmi` line prints its own before/after pair, so the counts are directly
# comparable.  poweroff ends the run cleanly.
cmds = (b"nmi 0\n"
        b"poweroff\n")
hdr = b'LXR1' + struct.pack('<I', size) + b'\0' * 504
if len(cmds) > 504:
    raise SystemExit("vkbd command block too large")
pad = (-size) % 512
kb = b'LXC1' + struct.pack('<I', len(cmds)) + cmds
kb += b'\0' * (512 - len(kb))
open(out, 'wb').write(bytes(img) + hdr + open(initrd, 'rb').read() + b'\0' * pad + kb + b'\0' * 512)
print("guest disk: %d bytes (vkbd=%d)" % (os.path.getsize(out), len(cmds)))
PY

echo "=== kernel: $KERNEL ($(stat -c%s "$KERNEL") bytes)  intercept=$INTERCEPT"
echo "=== launching NMI acceptance (COM1=$SER console=$SER2) ==="
timeout -s TERM "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$IMG",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$DISK",cache=writeback,if=ide,index=2 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    ${LXSMP:+-device loader,addr=0x5025,data=1,data-len=1} \
    ${INTERCEPT:+$( [ "$INTERCEPT" = 1 ] && echo "-device loader,addr=0x502A,data=1,data-len=1" )} \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:$SER" -serial "file:$SER2" >"$QERR" 2>&1
echo "qemu exit rc=$?"

echo
echo "=== NMI driver evidence ==="
grep -a "\[LX\].*NMI\|\[LX\].*nmi\|\[nmi\]" "$SER" "$SER2" | head -40 || true

echo
echo "=== verification ==="
rc=0
check() { if grep -aFq "$1" "$SER" "$SER2"; then echo "PASS: $2"; else echo "FAIL: $2"; rc=1; fi; }
if [ "$INTERCEPT" = 1 ]; then
    check "VMCB intercept W3=0x99800002"      "INTERCEPT_NMI bit present in VMCB"
fi
check "[LX] bzImage: v"                  "bzImage parsed"
check "Linux version"                    "real kernel booted"
check "[boot] NMI baseline:"             "guest printed boot-time NMI baseline"
check "NMI:"                             "/proc/interrupts has an NMI row"
check "[LX] guest NMI request port 0x624 -> vcpu0" "VMM accepted the guest injection request"
check "[nmi] before:"                    "guest sampled the pre-injection count"
check "[nmi] after:"                     "guest sampled the post-injection count"
if [ "$INTERCEPT" != 1 ]; then
    check "Uhhuh. NMI received"          "guest kernel's NMI handler actually ran"
fi

# The counts themselves must move.  Parse the two most recent NMI rows that
# follow the [nmi] markers and compare the sum of per-CPU counter columns.
python3 - "$SER2" "$INTERCEPT" <<'PY'
import re, sys
intercept = sys.argv[2] == '1'
# Only the guest console log has the clean before/after sample pair.  The
# VMM serial log prefixes every guest byte with a printk timestamp and
# interleaves [LX] lines, so mixing the two files makes "find the next NMI
# row" pick the wrong sample.
try:
    text = open(sys.argv[1], 'rb').read().decode('utf-8', 'replace')
except FileNotFoundError:
    text = ''


def count_after(marker):
    """Sum the per-CPU columns of the first NMI row after a marker."""
    pos = text.find(marker)
    if pos < 0:
        return None
    for line in text[pos + len(marker):].splitlines():
        if re.search(r'\bNMI:', line):
            nums = [int(x) for x in re.findall(r'(?<![\w-])\d+(?![\w-])',
                    line.split(':', 1)[1])]
            return (nums, sum(nums))
    return None


b = count_after('[nmi] before:')
a = count_after('[nmi] after:')
if b is None or a is None:
    print("FAIL: missing before/after NMI sample (before=%r after=%r)" % (b, a))
    sys.exit(1)
before, after = b[1], a[1]
print("NMI rows: before=%s after=%s" % (b[0], a[0]))
# EVENTINJ NMI bypasses INTERCEPT_NMI on AMD SVM, so the guest count must
# increase in BOTH modes.  The intercept-mode extra check is the W3 marker.
if after > before:
    print("PASS: guest NMI count increased %d -> %d" % (before, after))
    sys.exit(0)
print("FAIL: guest NMI count did not increase (%d -> %d)" % (before, after))
sys.exit(1)
PY
[ $? -ne 0 ] && rc=1

# VMM counters from the run's final dump (printed unconditionally).
python3 - "$SER" "$INTERCEPT" <<'PY'
import re, sys
intercept = sys.argv[2] == '1'
try:
    txt = open(sys.argv[1], 'rb').read().decode('utf-8', 'replace')
except FileNotFoundError:
    txt = ''
def get(key):
    m = re.findall(r'\b%s=(\d+)' % key, txt)
    return int(m[-1]) if m else -1
cmd, inj = get('nmi_cmd'), get('nmi_inj')
print("VMM counters: nmi_cmd=%d nmi_inj=%d nmi_exit=%d nmi_int=%d" %
      (cmd, inj, get('nmi_exit'), get('nmi_int')))
exit_n = get('nmi_exit')
int_on = get('nmi_int') == 1
ok = cmd > 0 and inj > 0 and exit_n == 0 and (int_on == intercept)
if ok:
    print("PASS: VMM armed NMI EVENTINJ (nmi_int=%d, EVENTINJ bypasses intercept)" % int_on)
else:
    print("FAIL: cmd=%d inj=%d exit=%d nmi_int=%d expected=%d" %
          (cmd, inj, exit_n, int_on, intercept))
sys.exit(0 if ok else 1)
PY
[ $? -ne 0 ] && rc=1

check "nxsh: powering off"               "poweroff ended the session cleanly"

echo
if [ "$rc" = 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit "$rc"
