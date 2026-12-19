#!/usr/bin/env bash
# 试编 KerneTile 胶水层（不链接）
set -u
ROOT=/mnt/e/NexOS/NexOS
OUT=$ROOT/build/ktprobe
mkdir -p "$OUT"

FLAGS="-m64 -mno-red-zone -mcmodel=kernel -ffreestanding -fno-exceptions -fno-rtti"
FLAGS="$FLAGS -fno-stack-protector -fno-pic -fno-pie -fcf-protection=none"
FLAGS="$FLAGS -fno-asynchronous-unwind-tables -fno-threadsafe-statics -fno-math-errno"
FLAGS="$FLAGS -nostdlib -O2 -fno-strict-aliasing -fpermissive -Wall -Wextra"
FLAGS="$FLAGS -DNEXOS_KT_NO_THREADS=1 -DNDEBUG"
FLAGS="$FLAGS -I$ROOT/third_party/kernetile/shim"
FLAGS="$FLAGS -I$ROOT/third_party/kernetile/include"
FLAGS="$FLAGS -include $ROOT/third_party/kernetile/shim/nexos_kt_prelude.h"

if g++ $FLAGS -I"$ROOT/.attic64" -c "$ROOT/.attic64/kt_glue.cpp" -o "$OUT/kt_glue.o" 2>"$OUT/kt_glue.log"; then
  echo "OK   kt_glue"
  size "$OUT/kt_glue.o"
  echo "--- undefined ---"
  readelf -sW "$OUT/kt_glue.o" | awk '$7=="UND"{print $8}' | sort -u | tr '\n' ' '
  echo
else
  echo "FAIL kt_glue"
  head -60 "$OUT/kt_glue.log"
  exit 1
fi
