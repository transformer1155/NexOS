#!/usr/bin/env bash
# Probe which C++ standard headers survive GCC 16 -ffreestanding.
set -u
cd /tmp
mkdir -p ktui_probe && cd ktui_probe
FLAGS="-m64 -ffreestanding -nostdlib -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-math-errno"
printf 'int probe_main(){return 0;}\n' > body.inc

for h in algorithm array atomic cassert cctype cfloat climits cmath concepts cstddef cstdint cstdio cstring functional initializer_list limits memory new optional span string string_view tuple type_traits utility vector; do
    printf '#include <%s>\n#include "body.inc"\n' "$h" > p.cpp
    if g++ $FLAGS -c p.cpp -o p.o >/dev/null 2>err.txt; then
        printf '  OK      %s\n' "$h"
    else
        printf '  BLOCKED %s  :: %s\n' "$h" "$(head -1 err.txt | cut -c1-100)"
    fi
done
