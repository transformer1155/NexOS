#!/usr/bin/env bash
# 探测哪些标准头在 -ffreestanding -nostdlib 下可用（决定 KerneTile 垫片范围）
cd /tmp || exit 1
rm -f probe_*.cpp probe_*.o
for h in algorithm array span optional memory atomic cmath cstring cstdio limits \
         utility tuple string_view numeric bit ranges variant initializer_list \
         mutex thread condition_variable vector cstdint cstddef type_traits new; do
  printf '#include <%s>\nint probe_%s(){return 0;}\n' "$h" "$(echo "$h" | tr -d '/.+-')" > "probe_$h.cpp"
  if g++ -ffreestanding -nostdlib -fno-exceptions -fno-rtti -m64 -mno-red-zone \
        -mcmodel=kernel -fno-pic -fno-pie -c "probe_$h.cpp" -o "probe_$h.o" 2>/dev/null; then
    echo "OK    <$h>"
  else
    echo "BLOCK <$h>"
  fi
done
