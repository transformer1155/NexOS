#!/bin/bash
# ============================================================================
#  run_lx_regressions_parallel.sh -- run the Linux-guest acceptance scripts
#  concurrently instead of one after another.
# ----------------------------------------------------------------------------
#  The serial runner costs 60-90 minutes for the full set.  Almost every script
#  is already namespaced (its own build/lxstor/*.img, its own /tmp/*_ser_*.log),
#  so they can overlap.  The two storage scripts are NOT namespaced against each
#  other -- both own build/lxstor/guest_disk.img and /tmp/stor_*.log -- so this
#  runner derives a resource slot per script and serialises only the scripts
#  that share a slot.  Everything else runs at full width.
#
#  usage:  run_lx_regressions_parallel.sh [-P N] [-t SECS] [script ...]
#          (default set = every run_linux_guest_*_kvm.sh that is safe to batch)
#
#  Per-script output: /tmp/lxpar_<stamp>/<name>.log
#  Summary:           /tmp/lxpar_<stamp>/SUMMARY.txt
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9

PAR=4
SCRIPT_TIMEOUT=1200
while [ $# -gt 0 ]; do
    case "$1" in
        -P) PAR="$2"; shift 2 ;;
        -t) SCRIPT_TIMEOUT="$2"; shift 2 ;;
        -*) echo "unknown flag: $1"; exit 9 ;;
        *)  break ;;
    esac
done

if [ $# -gt 0 ]; then
    SCRIPTS=("$@")
else
    SCRIPTS=(
        tools/verify/run_linux_guest_kvm.sh
        tools/verify/run_linux_guest_net_kvm.sh
        tools/verify/run_linux_guest_tcp_kvm.sh
        tools/verify/run_linux_guest_udp_kvm.sh
        tools/verify/run_linux_guest_ipv6_kvm.sh
        tools/verify/run_linux_guest_storage_kvm.sh
        tools/verify/run_linux_guest_storage_ata_backend_kvm.sh
        tools/verify/run_linux_guest_shell_kvm.sh
        tools/verify/run_linux_guest_smp_kvm.sh
        tools/verify/run_linux_guest_9p_kvm.sh
    )
fi

if [ ! -w /dev/kvm ]; then sudo chmod 666 /dev/kvm 2>/dev/null || true; fi
if [ ! -w /dev/kvm ]; then echo "FATAL: /dev/kvm not writable"; exit 3; fi
[ -f build/lx/vmlinuz ] || { echo "FATAL: build/lx/vmlinuz missing"; exit 2; }
[ -f build/lx/initramfs.cpio ] || { echo "FATAL: build/lx/initramfs.cpio missing"; exit 2; }
[ -f build/os_v2.img ] || { echo "FATAL: build/os_v2.img missing"; exit 2; }

STAMP=$(date +%m%d_%H%M%S)
OUT=/tmp/lxpar_$STAMP
mkdir -p "$OUT"
echo "IMAGE_SHA=$(sha256sum build/os_v2.img | cut -d' ' -f1)" | tee "$OUT/SUMMARY.txt"
echo "GIT_HEAD=$(git rev-parse --short HEAD)" | tee -a "$OUT/SUMMARY.txt"
echo "PAR=$PAR  scripts=${#SCRIPTS[@]}  started=$(date +%H:%M:%S)" | tee -a "$OUT/SUMMARY.txt"
echo "OUT=$OUT"

# A script owns every build/lxstor image and every /tmp log prefix it mentions.
# Two scripts share a slot if their slot key collides; flock then serialises them
# while the rest of the batch keeps running.
slot_of() {
    local s="$1" key
    key=$(grep -hoE 'build/lxstor/[A-Za-z0-9_]+\.img' "$s" 2>/dev/null | sed 's|.*/||' | sort -u | head -1)
    if [ -z "$key" ]; then
        key=$(grep -hoE '/tmp/[A-Za-z0-9_]+_' "$s" 2>/dev/null | sed 's|/tmp/||' | sort -u | head -1)
    fi
    [ -z "$key" ] && key=$(basename "$s" .sh)
    printf '%s' "$key" | tr -c 'A-Za-z0-9_.-' '_'
}

run_one() {
    local s="$1" name slot log t0 rc
    name=$(basename "$s" .sh)
    slot=$(slot_of "$s")
    log="$OUT/$name.log"
    t0=$(date +%s)
    # The storage pair shares slot "guest_disk.img": one waits for the other.
    (
        flock -w 1800 9 || { echo "LOCK_TIMEOUT"; exit 7; }
        timeout -s KILL "$SCRIPT_TIMEOUT" bash "$s" >"$log" 2>&1
        echo "RC=$?" >"$log.rc"
    ) 9>"/tmp/lx_slot_$slot.lock"
    rc=$(sed 's/RC=//' "$log.rc" 2>/dev/null); rm -f "$log.rc"
    t0=$(( $(date +%s) - t0 ))
    printf '%s|%s|%s\n' "$name" "${rc:-9}" "$t0"
}
export -f run_one slot_of
export OUT SCRIPT_TIMEOUT

echo "=== dispatch ==="
T0=$(date +%s)
printf '%s\n' "${SCRIPTS[@]}" \
  | xargs -P "$PAR" -n 1 -d '\n' bash -c 'run_one "$1"' _ \
  >"$OUT/results.raw" 2>"$OUT/dispatch.err" || true
[ -s "$OUT/dispatch.err" ] && cat "$OUT/dispatch.err"

{
    echo "=== per-script ==="
    while IFS='|' read -r name rc secs; do
        [ -z "$name" ] && continue
        if [ "$rc" = "0" ]; then verdict=PASS; else verdict=FAIL; fi
        printf '%-40s %-4s rc=%-3s %ss\n' "$name" "$verdict" "$rc" "$secs"
    done < <(sort "$OUT/results.raw")
    echo
    echo "=== aggregate FAIL lines ==="
    grep -ahE '^FAIL:' "$OUT"/*.log 2>/dev/null | sort | uniq -c | sort -rn | head -30
    echo
    echo "wall=$(( $(date +%s) - T0 ))s  par=$PAR  finished=$(date +%H:%M:%S)"
} | tee -a "$OUT/SUMMARY.txt"

fails=$(awk -F'|' '$2 != 0 {n++} END {print n+0}' "$OUT/results.raw")
echo "TOTAL_FAIL_SCRIPTS=$fails" | tee -a "$OUT/SUMMARY.txt"
[ "$fails" = "0" ] && exit 0 || exit 1
