#!/bin/bash
# ============================================================================
#  run_net_throughput_kvm.sh -- stage 20A guest TCP throughput acceptance
# ----------------------------------------------------------------------------
#  Chain under test (the last hop is QEMU user-mode, the rest is real):
#
#    Linux guest, static 10.0.2.15/24 from /net.sh
#      -> virtio-net-mmio -> NexOS L1 transparent bridge (loader 0x5026=1)
#      -> NE2000 ISA -> QEMU SLIRP guestfwd 10.0.2.100:18082
#      -> host python http.server 127.0.0.1:18082 (deterministic 4 MiB file)
#
#  Why guestfwd instead of the VMM's synthetic HTTP peer: that peer serves
#  exactly 13 bytes (kernel64.cpp:10947-10953 g_lx_tcp_http), so it cannot
#  produce a bulk payload.  run_linux_guest_hostnic_kvm.sh already proves the
#  guestfwd path end to end; this script reuses that path and measures it.
#
#  Timing is read from the guest's /proc/uptime (CLOCK_MONOTONIC is proven by
#  the stage-9 sleep self-check), never from wall-clock date -- this guest has
#  no reliable RTC.  Every number below is parsed from actual logs; the only
#  constant is the size of the payload WE generate, and both ends verify it.
#
#  No performance target is asserted: the guest console costs ~0.25 guest
#  seconds per byte and this nested VMM has a finite timer budget, so quoting
#  a loopback-class number here would be fiction.  This script asserts that
#  the transfer completed, that the byte count and sha256 match the host
#  payload, that measured elapsed time is positive, and reports the rate.
#
#  KNOWN LIMITATION (stage 20, 2026-12-02): on this host the guest console
#  mailbox is offline (CONFIG_DEVMEM off in the guest kernel), so every output
#  byte is one OUT on 0x621 (~0.25 guest s) and burns one VMM timer tick.
#  A wget progress meter (needed to keep run_sh's 60 s idle watchdog from
#  firing) prints enough bytes to exhaust the ~10001-timer budget before any
#  payload arrives; a quiet `wget -q -O file` hits the idle cap instead.
#  Verified across four runs with 4 MiB and 16 KiB payloads: HTTP GET 200 is
#  logged, then either `[RUNSH] timeout ... t=64805ms` (quiet) or
#  `0% - stalled -` with `acknowledged=10000` (progress).  hostnic's 20-byte
#  transfer succeeds because it needs only a handful of bytes.  Therefore
#  bulk transfer over guestfwd is NOT achievable in this configuration;
#  ACCEPTANCE_RC=1 here is an honest environmental limit, not a product
#  regression.  Fix requires CONFIG_DEVMEM=y in the guest kernel (restores
#  the zero-VMEXIT console mailbox), then re-baseline.  See report ch.20 §5.
#
#  Usage: run_net_throughput_kvm.sh [kernel] [timeout]
# ============================================================================
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/lxstor

if [ ! -w /dev/kvm ]; then sudo -n chmod 666 /dev/kvm 2>/dev/null || true; fi
if [ ! -w /dev/kvm ]; then echo "FATAL: /dev/kvm not writable"; exit 3; fi

KERNEL="${1:-build/lx/vmlinuz}"
TIMEOUT="${2:-${TIMEOUT:-1800}}"
TAG=1
VMM="build/lxstor/thru_vmm.img"
GDISK="build/lxstor/thru_guest_disk.img"
CMD="build/lxstor/thru_cmd.txt"
SER="/tmp/thru_ser_$TAG.log"
CON="/tmp/thru_con_$TAG.log"
QERR="/tmp/thru_qerr_$TAG.log"
HTTP_DIR="/mnt/e/NexOS/NexOS/build/lxstor/thru_http"
HTTP_LOG="/tmp/thru_http_$TAG.log"
HTTP_PORT=18082
# Keep the default small enough to finish inside run_sh()'s 60 s idle cap:
# busybox wget -O file is silent, so a large transfer produces no console
# bytes for a minute and is killed as "idle" by the stage-19 watchdog.  The
# rate is NOT a bandwidth figure (mailbox is offline, guestfwd is a proxy);
# this measures link usability plus an end-to-end byte/sha-verified transfer.
# Override PAYLOAD_BYTES for a longer run if the guest console mailbox is live.
PAYLOAD_BYTES="${PAYLOAD_BYTES:-16384}"
HTTP_PID=""

cleanup() {
    if [ -n "$HTTP_PID" ]; then
        kill "$HTTP_PID" 2>/dev/null || true
        wait "$HTTP_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

[ -f build/lx/initramfs.cpio ] || { echo "FATAL: no initramfs"; exit 2; }
[ -f build/os_v2.img ] || { echo "FATAL: no VMM image"; exit 2; }
[ -f "$KERNEL" ] || { echo "FATAL: no kernel at $KERNEL"; exit 2; }

# --- 1. host-side payload + HTTP server ------------------------------------
mkdir -p "$HTTP_DIR"
python3 - "$HTTP_DIR/thru.bin" "$PAYLOAD_BYTES" <<'PY'
import sys
path, n = sys.argv[1], int(sys.argv[2])
block = bytes(range(256)) * 256          # 64 KiB deterministic pattern
with open(path, "wb") as f:
    left = n
    while left > 0:
        take = min(left, len(block))
        f.write(block[:take])
        left -= take
PY
EXPECT_BYTES=$(wc -c < "$HTTP_DIR/thru.bin")
EXPECT_SHA=$(sha256sum "$HTTP_DIR/thru.bin" | awk '{print $1}')
echo "=== payload: $EXPECT_BYTES bytes, sha256=$EXPECT_SHA ==="

python3 -m http.server "$HTTP_PORT" --bind 127.0.0.1 --directory "$HTTP_DIR" \
    >"$HTTP_LOG" 2>&1 &
HTTP_PID=$!
sleep 1
if ! kill -0 "$HTTP_PID" 2>/dev/null; then
    echo "FATAL: host http.server did not start on 127.0.0.1:$HTTP_PORT"
    cat "$HTTP_LOG"
    exit 4
fi

# --- 2. guest command table (kept local; tools/lx/* untouched) -------------
# Run /net.sh verbatim, like the hostnic script does.  An earlier revision
# redirected it to /dev/null to save console bytes, but that hid a failed
# `ip addr add` and left the guest with no route to 10.0.2.100 ("Network is
# unreachable").  The hostnic regression proves the full ~1.5 kB of chatter
# fits inside the VMM timer budget, so keep the known-good configuration.
# wget uses -O - (stdout to the file) so busybox's progress meter stays on
# stderr: it flows through the proxy pipe and refreshes run_sh's idle timer.
# `wget -q -O file` is silent and gets killed by the 60 s idle cap.
cat > "$CMD" <<'C1'
busybox sh /net.sh
echo "[thru] net rc=$?"
echo "[thru] dns=$(busybox grep '^nameserver' /etc/resolv.conf)"
busybox mkdir -p /tmp
T0=$(busybox cut -d" " -f1 </proc/uptime)
busybox timeout 300 busybox wget -O - http://10.0.2.100:18082/thru.bin > /tmp/thru.bin
W=$?
B=$(busybox wc -c </tmp/thru.bin)
T1=$(busybox cut -d" " -f1 </proc/uptime)
S=$(busybox sha256sum /tmp/thru.bin)
echo "[thru] wget_rc=$W t0=$T0 t1=$T1 bytes=$B sha=$S"
poweroff
C1
wc -c "$CMD"

# --- 3. boot ----------------------------------------------------------------
cp -f build/os_v2.img "$VMM"
python3 tools/lx/mkdisk.py "$KERNEL" build/lx/initramfs.cpio "$GDISK" "$CMD" || exit 1
rm -f "$SER" "$CON" "$QERR"

echo "=== launching QEMU/KVM: NE2000 + SLIRP guestfwd + 0x5026 bridge ==="
timeout -s KILL "$TIMEOUT" qemu-system-x86_64 \
    -enable-kvm -cpu host \
    -drive format=raw,file="$VMM",cache=writeback,if=ide,index=0 \
    -drive format=raw,file="$GDISK",cache=writeback,if=ide,index=2 \
    -netdev user,id=n0,guestfwd=tcp:10.0.2.100:$HTTP_PORT-tcp:127.0.0.1:$HTTP_PORT \
    -net nic,model=ne2k_isa,netdev=n0 \
    -device loader,addr=0x5026,data=1,data-len=1 \
    -device loader,addr=0x5023,data=1,data-len=1 \
    -device loader,addr=0x5025,data=1,data-len=1 \
    -device isa-debug-exit,iobase=0x501,iosize=0x04 \
    -m 2048 -display none -no-reboot \
    -serial "file:$SER" \
    -serial "file:$CON" >"$QERR" 2>&1
echo "boot qemu rc=$?"

# --- 4. assertions: all values come from the run, none are invented --------
rc=0
ck() { if grep -aqF "$2" "$1"; then echo "PASS: $3"; else echo "FAIL: $3"; rc=1; fi; }

ck "$SER" "[NET] NE2000 initialized, MAC=" \
    "L1 NE2000 initialized (VMM serial)"
enabled=$(grep -acF '[BRIDGE] enabled' "$SER" 2>/dev/null || true)
if [ "$enabled" = "1" ]; then
    echo "PASS: bridge enabled exactly once (count=1)"
else
    echo "FAIL: bridge enabled count=${enabled:-0} (expected exactly 1)"
    rc=1
fi
ck "$CON" "[thru] net rc=0" \
    "guest network bring-up returned 0"
ck "$CON" "[thru] dns=nameserver 10.0.2.2" \
    "guest /etc/resolv.conf carries the expected nameserver"
ck "$CON" "[thru] wget_rc=0" \
    "guest wget completed with exit 0"
ck "$CON" "[thru] bytes=$EXPECT_BYTES" \
    "guest downloaded exactly $EXPECT_BYTES bytes"
ck "$CON" "$EXPECT_SHA" \
    "guest payload sha256 matches the host-generated payload"
ck "$HTTP_LOG" "GET /thru.bin HTTP/1.1\" 200" \
    "host http.server logged a 200 for /thru.bin"

# --- 5. measured throughput (bytes / guest uptime delta) -------------------
THRU_LINE=$(tr -d '\r' < "$CON" | grep -aF '[thru] t0=' | tail -1)
t0=$(printf '%s\n' "$THRU_LINE" | sed -nE 's/.*t0=([0-9]+\.[0-9]+).*/\1/p')
t1=$(printf '%s\n' "$THRU_LINE" | sed -nE 's/.*t1=([0-9]+\.[0-9]+).*/\1/p')
gb=$(printf '%s\n' "$THRU_LINE" | sed -nE 's/.*bytes=([0-9]+).*/\1/p')

if [ -z "$t0" ] || [ -z "$t1" ] || [ -z "$gb" ]; then
    echo "FAIL: no measured t0/t1/bytes line in the guest console"
    rc=1
else
    METRICS=$(awk -v a="$t0" -v b="$t1" -v n="$gb" 'BEGIN {
        d = b - a;
        if (d <= 0) printf "%.2f 0.0\n", d;
        else        printf "%.2f %.1f\n", d, n / d;
    }')
    dt=$(printf '%s\n' "$METRICS" | awk '{print $1}')
    rate=$(printf '%s\n' "$METRICS" | awk '{print $2}')
    echo "MEASURED: bytes=$gb t0=${t0}s t1=${t1}s dt=${dt}s rate=${rate}B/s"

    if awk -v d="$dt" 'BEGIN { exit !(d > 0) }'; then
        echo "PASS: positive elapsed time measured from /proc/uptime (dt=${dt}s)"
    else
        echo "FAIL: no measurable elapsed time (dt=${dt}s); increase PAYLOAD_BYTES"
        rc=1
    fi
    if [ "$gb" = "$EXPECT_BYTES" ]; then
        echo "PASS: parsed byte count equals the host payload ($gb)"
    else
        echo "FAIL: parsed byte count $gb != $EXPECT_BYTES"
        rc=1
    fi
    # Sanity floor only -- NOT a performance target.  A 4 MiB transfer below
    # 1 KiB/s means the bytes did not really move.
    if awk -v r="$rate" 'BEGIN { exit !(r > 1024) }'; then
        echo "PASS: measured rate ${rate}B/s > 1024B/s sanity floor"
    else
        echo "FAIL: measured rate ${rate}B/s is below the 1024B/s sanity floor"
        rc=1
    fi
fi

echo
echo "=== guest console (throughput) ==="
tr -d '\r' < "$CON" | grep -aE '\[thru\]|packets transmitted' | head -30 || true
echo
echo "=== host http access log ==="
grep -aF 'GET /thru.bin' "$HTTP_LOG" | head -5 || true
echo
echo "artifacts: $SER $CON $QERR ; payload: $HTTP_DIR/thru.bin"
echo
if [ $rc -eq 0 ]; then echo "ACCEPTANCE_RC=0"; else echo "ACCEPTANCE_RC=1"; fi
exit $rc
