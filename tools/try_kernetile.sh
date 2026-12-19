#!/usr/bin/env bash
# 单独试编 KerneTile 各 TU（不链接），验证 freestanding 垫片是否够用。
# 用法：wsl -d kali-restored -- bash /mnt/e/NexOS/NexOS/tools/try_kernetile.sh
set -u
ROOT=/mnt/e/NexOS/NexOS
OUT=$ROOT/build/ktprobe
mkdir -p "$OUT"

FLAGS="-m64 -mno-red-zone -mcmodel=kernel -ffreestanding -fno-exceptions -fno-rtti"
FLAGS="$FLAGS -fno-stack-protector -fno-pic -fno-pie -fcf-protection=none"
FLAGS="$FLAGS -fno-asynchronous-unwind-tables -fno-threadsafe-statics"
FLAGS="$FLAGS -fno-math-errno"
FLAGS="$FLAGS -nostdlib -O2 -fno-strict-aliasing -fpermissive"
FLAGS="$FLAGS -DNEXOS_KT_NO_THREADS=1 -DNDEBUG"
FLAGS="$FLAGS -I$ROOT/third_party/kernetile/shim"
FLAGS="$FLAGS -I$ROOT/third_party/kernetile/include"
FLAGS="$FLAGS -include $ROOT/third_party/kernetile/shim/nexos_kt_prelude.h"

rc=0
for f in \
  third_party/kernetile/src/cpu/cpu_rasterizer.cpp \
  third_party/kernetile/src/tile/tile_binner.cpp \
  third_party/kernetile/src/tile/dirty_tracker.cpp \
  third_party/kernetile/src/fx/clip_stack.cpp \
  third_party/kernetile/src/fx/dual_kawase_blur.cpp \
  third_party/kernetile/shim/kt_alloc.cpp
do
  name=$(basename "$f" .cpp)
  if g++ $FLAGS -c "$ROOT/$f" -o "$OUT/$name.o" 2> "$OUT/$name.log"; then
    sz=$(stat -c%s "$OUT/$name.o")
    printf "OK    %-24s %8d B\n" "$name" "$sz"
  else
    printf "FAIL  %-24s\n" "$name"
    head -40 "$OUT/$name.log"
    rc=1
  fi
done

echo "---- 符号检查（未定义符号）----"
for o in "$OUT"/*.o; do
  [ -f "$o" ] || continue
  undef=$(readelf -sW "$o" 2>/dev/null | awk '$7=="UND"{print $8}' | sort -u | tr '\n' ' ')
  printf "%-24s %s\n" "$(basename "$o")" "$undef"
done
exit $rc
