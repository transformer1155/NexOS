#!/usr/bin/env bash
# 列出 kernel64.elf 里最大的 .bss 符号（定位谁吃掉了 HEAP_START）
set -u
cd /mnt/e/NexOS/NexOS || exit 1
readelf -sW build/kernel64.elf \
  | awk 'NF>=8 && ($4=="OBJECT" || $4=="NOTYPE") && $7!="UND" { printf "%10d  %s\n", strtonum("0x" $3), $8 }' \
  | sort -rn | head -30
