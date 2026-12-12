#!/bin/bash
# ============================================================================
#  run_linux_guest_kvm.sh -- boot a REAL Linux bzImage as an SVM guest
# ----------------------------------------------------------------------------
#  Boot a copy of os_v2.img with 0x5023=1 (Linux-guest mode) and a real
#  bzImage attached as the PRIMARY SLAVE ide disk.  The 64-bit kernel reads
#  that disk with ATA PIO, parses the setup header, relocates an NPT window,
#  builds a boot_params zeropage and enters the kernel at code32_start+0x200.
#
#  Evidence we look for on the shared serial port:
#    [LX] bzImage: v2.15 ...            header parsed
#    [LX] NPT: GPA 0.. -> HPA ...       relocated nested page table
#    [LX] boot_params @GPA=90000 ...    zeropage + e820
#    Linux version ...                  THE KERNEL ITSELF PRINTING
#
#  Usage: run_linux_guest_kvm.sh [path-to-bzImage] [timeout-seconds]
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxsmp

# A fresh WSL boot resets /dev/kvm to root:kvm with mode 660.  Without this
# the run fails with "Could not access KVM kernel module: Permission denied"
# and no serial file at all, which looks like a kernel bug rather than a
# host permission problem.
if [ ! -w /dev/kvm ]; then
    sudo chmod 666 /dev/kvm 2>/dev/null || true
fi
if [ ! -w /dev/kvm ]; then
    echo "FATAL: /dev/kvm is not writable; run 'sudo chmod 666 /dev/kvm'"
    exit 3
fi

KERNEL="${1:-build/lx/vmlinuz}"
# 600 s was not enough once this script runs inside the parallel runner: the
# full SMP boot (2 vCPUs, guest-side self-tests, then the halt handshake) takes
# ~540 s wall on a quiet host, so a -P 4 run with three other QEMUs on the same
# cores pushed it past 600 and SIGTERM'd the guest *after* it had already
# halted -- the run then reported five bogus FAILs because the VMM never
# reached its summary lines.  Measured, not guessed: see AGENT_CHANNEL M-051.
TIMEOUT="${2:-1200}"
IMG="build/lxsmp/lx_kvm.img"
SER="build/lxsmp/lx_serial.log"
QERR="build/lxsmp/lx_qemu_stderr.log"

if [ ! -f "$KERNEL" ]; then
    echo "FATAL: kernel image not found: $KERNEL"
    exit 2
fi

cp -f build/os_v2.img "$IMG" || exit 1
rm -f "$SER" "$QERR"

# ---- build the guest disk: bzImage, then a self-describing initrd block ----
# Layout (512-byte sectors):
#   0                 ..  LBA 32768   bzImage, zero-padded
#   LBA 32768                          "LXR1" + u32 size + padding
#   LBA 32769                          initramfs cpio
DISK="build/lxsmp/kernel_disk.img"
INITRD_LBA=32768
if [ "${SKIP_INITRD:-0}" = "1" ]; then
    cp -f "$KERNEL" "$DISK"
else
    if [ ! -f build/lx/initramfs.cpio ]; then
        echo "FATAL: build/lx/initramfs.cpio missing (run tools/lx/build_initramfs.sh)"
        exit 2
    fi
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
open(out,'wb').write(bytes(img) + hdr + open(initrd,'rb').read())
print("guest disk: %d bytes (kernel %d, initrd %d)" % (os.path.getsize(out), len(img), size))
PY
fi

echo "=== kernel : $KERNEL ($(stat -c%s "$KERNEL") bytes)"
echo "=== launching QEMU/KVM with 0x5023=1 + 0x5025=1 (Linux guest, 2 vCPUs) ==="
timeout -s TERM "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$IMG",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$DISK",cache=writeback,if=ide,index=2 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    -device loader,addr=0x5025,data=1,data-len=1 \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:$SER" >"$QERR" 2>&1
echo "qemu exit rc=$?"

echo
echo "=== [LX] driver evidence ==="
grep -a "\[LX\]" "$SER" | head -40 || true

echo
echo "=== guest kernel output (serial) ==="
grep -aE "Linux version|Booting the kernel|Decompressing|Kernel command line|Memory:|panic|Call Trace|ACPI|smpboot|clocksource|Calibrating" "$SER" | head -40 || true

echo
echo "=== verification ==="
rc=0
check() { if grep -aFq "$1" "$SER"; then echo "PASS: $2"; else echo "FAIL: $2"; rc=1; fi; }
check "[LX] bzImage: v"          "bzImage setup header parsed"
check "[LX] NPT: GPA 0.."        "relocated NPT built (GPA != HPA)"
check "[LX] boot_params @GPA="   "boot_params zeropage + e820 built"
check "[LX] VMRUN"               "VMRUN issued"
check "Linux version"            "the real kernel printed its banner"
check "[LX] result:"             "bring-up completed and reported"
check "GUEST-INIT"               "a user-mode process ran on the far side"
check "Run /init as init process" "kernel handed control to /init"
check "completed 5/5 sleeps"      "the guest's own nanosleep()s returned"

# --- ACPI / APIC mode ---------------------------------------------------
# Before the MADT existed the kernel booted in APIC_VIRTUAL_WIRE_NO_CONFIG:
# no IOAPIC, no routing, PIT behind the 8259.  These three lines are what
# prove it now takes the APIC path.  Their absence is not a cosmetic
# difference: without them the IOAPIC redirection table is never written and
# the LAPIC timer is never programmed.
check "ACPI: RSDP 0x00000000000F0000"           "the guest found our ACPI tree"
check "ACPI: Using IOAPIC for interrupt routing" "the guest routes IRQs through the IOAPIC"
check "APIC: Switch to symmetric I/O mode setup" "the guest selected symmetric APIC mode"

# The IOAPIC and the LAPIC timer must have been *programmed*, not merely
# probed.  Both are high-water marks: the kernel masks every redirection
# entry and the timer again on its way out, so the final register values
# always look "masked" after a clean shutdown.
#
# The LAPIC timer counts as programmed either in periodic/one-shot mode
# (TMICT != 0, so icr > 0) or in TSC-deadline mode (LVT timer mode bits =
# 2, i.e. bit 18 of lvt_active set; the kernel then never writes TMICT, so
# icr == 0 is the *expected* value there).
apic_line=$(grep -a "\[LX\] apic:" "$SER" | tail -1)
field() { printf '%s' "$apic_line" | sed -n "s/.*$1=\([0-9]*\).*/\1/p"; }
ioapic_wr=$(field ioapic_wr)
ioapic_unmasked=$(field ioapic_unmasked)
lvt_active=$(printf '%s' "$apic_line" | sed -n 's/.*lvt_active=0x\([0-9A-Fa-f]*\).*/\1/p')
icr=$(field icr)
lapic_ticks=$(field lapic_ticks)
lapic_eoi=$(field lapic_eoi)

if [ -n "$ioapic_wr" ] && [ "$ioapic_wr" -gt 0 ]; then
    echo "PASS: the guest wrote the IOAPIC ($ioapic_wr MMIO writes, $ioapic_unmasked RTE unmaskings)"
else
    echo "FAIL: IOAPIC was never written (ioapic_wr=${ioapic_wr:-?})"; rc=1
fi
if [ -n "$lvt_active" ] && [ "$lvt_active" != "0" ]; then
    if [ "$((16#$lvt_active & 0x40000))" -ne 0 ]; then
        echo "PASS: the LAPIC timer was programmed (TSC-deadline mode, lvt_active=0x$lvt_active icr=$icr)"
    elif [ -n "$icr" ] && [ "$icr" -gt 0 ]; then
        echo "PASS: the LAPIC timer was programmed (lvt_active=0x$lvt_active icr=$icr)"
    else
        echo "FAIL: LAPIC timer never programmed (lvt_active=${lvt_active:-?} icr=${icr:-?})"; rc=1
    fi
else
    echo "FAIL: LAPIC timer never programmed (lvt_active=${lvt_active:-?} icr=${icr:-?})"; rc=1
fi
if [ -n "$lapic_ticks" ] && [ "$lapic_ticks" -gt 0 ] && [ -n "$lapic_eoi" ] && [ "$lapic_eoi" -gt 0 ]; then
    echo "PASS: the LAPIC timer fired and was acknowledged ($lapic_ticks ticks, $lapic_eoi EOIs)"
else
    echo "FAIL: no LAPIC timer activity (ticks=${lapic_ticks:-?} eoi=${lapic_eoi:-?})"; rc=1
fi

# The real proof that the timer drives the guest: every injected vector was
# acknowledged somewhere -- the 8259 during early boot, the LAPIC once the
# kernel switched over.  A mismatch means either a flood (injected >> acked)
# or deliveries that never arrived (acked == 0 with injected > 0), both of
# which "boot ok" alone would hide.
irc_line=$(grep -a "\[LX\] irq:" "$SER" | tail -1)
inj=$(printf '%s' "$irc_line" | sed -n 's/.*injected=\([0-9]*\).*/\1/p')
acked=$(printf '%s' "$irc_line" | sed -n 's/.*acked=\([0-9]*\).*/\1/p')
if [ -n "$inj" ] && [ -n "$acked" ] && [ "$inj" -gt 100 ] && [ "$inj" = "$acked" ]; then
    echo "PASS: interrupt accounting balances (injected=$inj acked=$acked)"
else
    echo "FAIL: interrupt accounting unbalanced (injected=${inj:-?} acked=${acked:-?})"
    rc=1
fi

echo
echo "=== tail ==="
tail -25 "$SER" 2>/dev/null || true
# --- SMP ---------------------------------------------------------------
check "[LX] CPUs advertised to the guest: 2" "MADT advertises two processors"
# "smpboot: CPU1 is up" only exists in the CPU-hotplug thaw path in this
# kernel (thaw_secondary_cpus.cold); regular bring-up never prints it.
# The kernel's own bring-up report is the real evidence that CPU1 came up.
check "smp: Brought up 1 node, 2 CPUs"               "CPU1 came up under Linux"
check "[LX] vcpu1: SIPI vector"                      "the VMM built the AP's VMCB on the SIPI"

echo
echo "ACCEPTANCE_RC=$rc"
exit $rc
