#!/bin/bash
# ============================================================================
#  run_pci_passthrough_kvm.sh -- Route B stage 4 acceptance test
# ----------------------------------------------------------------------------
#  Boot a COPY of os_v2.img under nested KVM (AMD-V).  Inject 0x5022=1 so the
#  64-bit kernel selects the PCI-passthrough bring-up instead of the HLT stub.
#  Stage 5 runs a 64-bit long-mode guest with NPT (nested paging) enabled:
#    1. real storage controller scanned (PASSTHROUGH TARGET)
#    2. guest triggered a disk-read #VMEXIT (guest doorbell)
#    3. physical LBA0 boot signature 0x55AA found
#    4. VMCB in long mode (EFER.LME|LMA, CR0.PG, CR4.PAE)
#    5. NPT enabled (nested_ctl=1, nCR3 installed)
#    6. guest MMIO store -> NPF emulated -> MAGIC written to real FB HPA
#    7. final GREEN with longmode=1 mmio_ok=1 npf=0
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/pt

IMG="build/pt/pt_kvm.img"
SER="build/pt/pt_serial.log"
QERR="build/pt/pt_qemu_stderr.log"
cp -f build/os_v2.img "$IMG" || exit 1
rm -f "$SER" "$QERR"

echo "=== launching QEMU/KVM with 0x5022=1 (Route B) ==="
timeout -s TERM 45 qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$IMG",cache=writeback,if=ide,index=0 \
    -device loader,addr=0x5022,data=1,data-len=1 \
    -device loader,addr=0x5021,data=1,data-len=1 \
    -m 2048 -display none -no-reboot \
    -serial "file:$SER" >"$QERR" 2>&1
echo "qemu exit rc=$?"

echo
echo "=== [PT] serial evidence ==="
grep -a "\[PT\]" "$SER" | head -80 || true

echo
echo "=== verification ==="
rc=0
# Fixed-string match: evidence lines contain '[' ']' '(' '*' (e.g. FB[0])
# that are regex metacharacters and must be matched literally.
check() { if grep -aFq "$1" "$SER"; then echo "PASS: $2"; else echo "FAIL: $2"; rc=1; fi; }
check "PASSTHROUGH TARGET"      "stage1: real storage controller scanned"
check "stage2 config proxy"     "stage2: guest config-space read proxied from real hardware"
check "guest doorbell"          "stage3: guest triggered disk-read VMEXIT"
check "boot signature 0x55AA: FOUND" \
                                "stage3: physical LBA0 has 0x55AA signature"
check "VMCB long-mode: EFER=00001D00 CR0=80000031 CR4=00000020" \
                                "stage5: guest VMCB in 64-bit long mode"
check "VMCB NPT: nested_ctl=00000001" \
                                "stage5: nested paging enabled in VMCB"
check "NPT live: nPML4="        "stage5: NPT page tables built and activated"
check "MMIO emulation: GPA=30000000 val(RAX)=0000009B FB[0]=0000009B MAGIC OK" \
                                "stage5: 64-bit guest MMIO store reached real framebuffer"
check "longmode=1 npf=0"        "stage5: long-mode guest clean, no unexpected NPF"
check "64-bit long-mode + NPT passthrough GREEN" \
                                "overall: long-mode + NPT passthrough GREEN"

echo
echo "=== tail of serial log ==="
tail -15 "$SER" 2>/dev/null || true
echo
echo "ACCEPTANCE_RC=$rc"
exit $rc
