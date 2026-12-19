#!/usr/bin/env bash
# 对比含/不含 KerneTile 两次链接的 __bss_end，量化 KerneTile 的 bss 增量。
set -u
cd /mnt/e/NexOS/NexOS || exit 1

LD=.attic64/linker64.ld
cp "$LD" /tmp/linker64.ld.bak || exit 1
trap 'cp /tmp/linker64.ld.bak "$LD"; echo "[cmp] linker64.ld 已恢复";' EXIT
sed -i 's/0x820000/0xA00000/g' "$LD"

# 从 Makefile 的 KERNEL64_OBJS 定义里抠出完整目标列表
OBJS=$(make -n build/kernel64.elf 2>/dev/null \
       | grep -o 'build/[A-Za-z0-9_.-]*\.o' | sort -u | tr '\n' ' ')
LIBS="--start-group build/libharfbuzz.a build/libfreetype.a --end-group"

echo "[cmp] 全量目标数: $(echo $OBJS | wc -w)"

link() {  # $1 = 输出, $2 = 排除正则
  local out=$1; local excl=$2
  local sel=""
  for o in $OBJS; do
    case "$o" in
      *kt_*) [ -n "$excl" ] && continue ;;
    esac
    sel="$sel $o"
  done
  ld -m elf_x86_64 -nostdlib -T "$LD" -z noexecstack --unresolved-symbols=ignore-all \
     -o "$out" $sel $LIBS 2>/dev/null
}

link /tmp/k64_with.elf x
link /tmp/k64_without.elf ""

for f in /tmp/k64_without.elf /tmp/k64_with.elf; do
  end=$(readelf -sW "$f" | awk '$8=="__bss_end"{print $2}' | head -1)
  st=$(readelf -sW "$f"  | awk '$8=="__bss_start"{print $2}' | head -1)
  txt=$(readelf -lW "$f" | awk '/LOAD/{ if ($6!="0x000000") print }' | head -1)
  printf "%-24s __bss_start=%s  __bss_end=%s  bss_bytes=%d\n" \
    "$(basename $f)" "$st" "$end" $(( 0x$end - 0x$st ))
done

w=$(readelf -sW /tmp/k64_with.elf    | awk '$8=="__bss_end"{print $2}' | head -1)
o=$(readelf -sW /tmp/k64_without.elf | awk '$8=="__bss_end"{print $2}' | head -1)
echo "[cmp] KerneTile bss 增量 = $(( 0x$w - 0x$o )) B"
echo "[cmp] HEAP_START = 0x820000 = 8323072；含 KT 时超出 $(( 0x$w - 0x820000 )) B"
