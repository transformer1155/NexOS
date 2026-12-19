#!/usr/bin/env bash
# 把崩溃 rip 映射回 kernel64.elf 的函数符号
set -u
cd /mnt/e/NexOS/NexOS || exit 1
RIP=${1:-0x22A1E3}
echo "=== rip=$RIP ==="
python3 - "$RIP" <<'PY'
import subprocess, sys, re
rip = int(sys.argv[1], 16)
out = subprocess.run(["readelf","-sW","build/kernel64.elf"],
                     capture_output=True, text=True).stdout
syms = []
for line in out.splitlines():
    p = line.split()
    if len(p) >= 8 and p[3] in ("FUNC","OBJECT","NOTYPE"):
        try:
            addr = int(p[1], 16)
            size = int(p[2])
        except ValueError:
            continue
        if p[6] == "UND":
            continue
        syms.append((addr, size, p[3], p[7]))
syms.sort()
best = None
for addr, size, typ, name in syms:
    if addr <= rip:
        best = (addr, size, typ, name)
    else:
        break
if best:
    addr, size, typ, name = best
    off = rip - addr
    print(f"  符号   : {name}  ({typ})")
    print(f"  起始   : 0x{addr:X}   大小 {size}")
    print(f"  偏移   : +0x{off:X} ({off})  {'[越界!]' if size and off >= size else ''}")
else:
    print("  未找到符号")
PY
echo "=== 该地址附近的反汇编 ==="
objdump -d --start-address=$(printf "0x%X" $(( RIP - 48 ))) \
             --stop-address=$(printf "0x%X" $(( RIP + 32 ))) \
             build/kernel64.elf 2>/dev/null | tail -30
