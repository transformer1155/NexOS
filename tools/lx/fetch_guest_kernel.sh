#!/bin/bash
# ============================================================================
#  fetch_guest_kernel.sh -- (re)install the L2 guest kernel
# ----------------------------------------------------------------------------
#  The guest kernel is NOT built here and NOT tracked in build/.  It must be
#  exactly 7.2.15+kali-amd64, because every virtio/ext4 module that the
#  initramfs carries (tools/lx/modules/*.ko) has
#      vermagic=7.2.15+kali-amd64 SMP preempt mod_unload
#  A kernel from any other build refuses those modules with
#      "this_module section size must match the kernel's built struct module
#       size at run time"
#  and every network/storage assertion dies for reasons that look like driver
#  bugs.  That exact mistake has already cost one full debugging session.
#
#  Expected header fingerprint (checked below):
#      setup_sects=39  payload=20480  init_size=63234048  size=14545408
#
#  usage: fetch_guest_kernel.sh [-f]     (-f forces a re-download)
# ============================================================================
set -e
cd "${1:-$(dirname "$0")/../..}" 2>/dev/null || true
cd "$(dirname "$0")/../.." || exit 9

VER=7.2.15-1kali1
KVER=7.2.15+kali-amd64
BINPKG=linux-binary-$KVER
REL=pool/main/l/linux/${BINPKG}_${VER}_amd64.deb
MIRRORS="https://mirrors.tuna.tsinghua.edu.cn/kali https://http.kali.org/kali"

CACHE=/tmp/${BINPKG}_${VER}_amd64.deb
DEST=tools/lx/kernel/vmlinuz-$KVER
EXPECT_SIZE=14545408

if [ "$1" = "-f" ]; then rm -f "$CACHE"; fi

if [ ! -s "$CACHE" ]; then
    ok=0
    for m in $MIRRORS; do
        echo "GET $m/$REL"
        if timeout 900 curl -fL --retry 2 -o "$CACHE" "$m/$REL"; then ok=1; break; fi
    done
    [ "$ok" = "1" ] || { echo "FATAL: download failed on every mirror"; exit 2; }
fi

rm -rf /tmp/lxkbin && mkdir -p /tmp/lxkbin
dpkg-deb -x "$CACHE" /tmp/lxkbin
SRC=/tmp/lxkbin/usr/lib/modules/$KVER/vmlinuz
[ -f "$SRC" ] || { echo "FATAL: $SRC not in package"; exit 3; }

mkdir -p tools/lx/kernel
cp -f "$SRC" "$DEST"
cp -f "$DEST" build/lx/vmlinuz

sz=$(stat -c%s "$DEST")
if [ "$sz" != "$EXPECT_SIZE" ]; then
    echo "FATAL: vmlinuz is $sz bytes, expected $EXPECT_SIZE -- wrong package build"; exit 4
fi

python3 - "$DEST" <<'PY'
import struct, sys
d = open(sys.argv[1], 'rb').read(0x300)
ss = d[0x1F1]
payload = (ss + 1) * 512
init_size = struct.unpack('<I', d[0x260:0x264])[0]
print("setup_sects=%d payload=%d init_size=%d" % (ss, payload, init_size))
if (ss, payload, init_size) != (39, 20480, 63234048):
    print("FATAL: header fingerprint does not match the 7.2.15+kali build"); sys.exit(5)
PY

echo
echo "installed: $DEST  ->  build/lx/vmlinuz"
echo "modules must stay vermagic=7.2.15+kali-amd64; spot-check:"
strings tools/lx/modules/virtio_net.ko | grep -m1 vermagic=
