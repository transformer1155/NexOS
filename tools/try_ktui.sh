#!/usr/bin/env bash
# 试编 KTUI L1~L5（不链接）
set -u
ROOT=/mnt/e/NexOS/NexOS
OUT=$ROOT/build/ktuiprobe
mkdir -p "$OUT"
FLAGS="-m64 -mno-red-zone -mcmodel=kernel -ffreestanding -fno-exceptions -fno-rtti \
-fno-stack-protector -fno-pic -fno-pie -fcf-protection=none \
-fno-asynchronous-unwind-tables -fno-threadsafe-statics -fno-math-errno \
-nostdlib -O2 -fno-strict-aliasing -fpermissive -Wall -Wextra \
-DNEXOS_KT_NO_THREADS=1 -DNDEBUG \
-I$ROOT/third_party/kernetile/shim -I$ROOT/third_party/kernetile/include \
-I$ROOT/third_party/ktui/include -I$ROOT/.attic64 \
-include $ROOT/third_party/kernetile/shim/nexos_kt_prelude.h"

for f in "$ROOT/third_party/ktui/src/ktui_core.cpp" "$ROOT/.attic64/ktui_glue.cpp" "$ROOT/.attic64/ktui_compositor.cpp"; do
    echo "=== $(basename "$f") ==="
    g++ $FLAGS -c "$f" -o "$OUT/$(basename "$f" .cpp).o" 2>&1 | head -70
done
echo "=== objects ==="
ls -l "$OUT"/*.o 2>/dev/null && size "$OUT"/*.o 2>/dev/null
