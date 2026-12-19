#!/usr/bin/env bash
# 临时放宽 linker64.ld 的 HEAP_START ASSERT，链接一次，测出 kernel64 .bss 真实端点。
# 测完自动恢复 linker64.ld。
set -u
cd /mnt/e/NexOS/NexOS || exit 1

LD=.attic64/linker64.ld
cp "$LD" /tmp/linker64.ld.bak || exit 1

trap 'cp /tmp/linker64.ld.bak "$LD"; echo "[measure] linker64.ld 已恢复";' EXIT

sed -i 's/0x820000/0xA00000/g' "$LD"

echo "[measure] 重新链接 kernel64.elf ..."
make build/kernel64.elf >/tmp/measure_build.log 2>&1
if [ ! -f build/kernel64.elf ]; then
  echo "[measure] 链接失败，尾部日志："
  tail -20 /tmp/measure_build.log
  exit 1
fi

echo "=== LOAD segments ==="
readelf -lW build/kernel64.elf | grep -E "LOAD|Type" | head -10

echo "=== bss 端点符号 ==="
readelf -sW build/kernel64.elf \
  | awk '$8 ~ /^(_end|__bss_start|__bss_end|bss_end|end)$/ {printf "  %-16s %s\n", $8, $2}' \
  | sort -u

echo "=== 文件大小 ==="
stat -c%s build/kernel64.bin 2>/dev/null || echo "(kernel64.bin 未生成)"
