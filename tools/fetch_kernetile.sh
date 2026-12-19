#!/usr/bin/env bash
# 拉取 KerneTile core/ 可移植子集（纯 CPU 瓦片光栅化路径）到 third_party/kernetile/
# 许可：MIT（见 third_party/kernetile/LICENSE）
set -u
BASE="https://raw.githubusercontent.com/Laster-dev/KerneTile/main/core"
DST="E:/NexOS/NexOS/third_party/kernetile"

INC="
atlas/atlas_types.hpp
atlas/dynamic_atlas.hpp
atlas/shelf_packer.hpp
core/log.hpp
core/primitives.hpp
core/tile_header.hpp
core/types.hpp
cpu/cpu_rasterizer.hpp
fx/blur_types.hpp
fx/clip_stack.hpp
fx/dual_kawase_blur.hpp
math/color.hpp
math/color_space.hpp
math/rect.hpp
math/sdf.hpp
math/shadow.hpp
math/vec.hpp
text/stem_darkening.hpp
tile/dirty_tracker.hpp
tile/tile_binner.hpp
tile/tile_grid.hpp
"

SRC="
cpu/cpu_rasterizer.cpp
tile/tile_binner.cpp
tile/dirty_tracker.cpp
fx/clip_stack.cpp
fx/dual_kawase_blur.cpp
"

fail=0
for f in $INC; do
  mkdir -p "$DST/include/kernetile/$(dirname "$f")"
  if ! curl --ssl-no-revoke -sfL "$BASE/include/kernetile/$f" -o "$DST/include/kernetile/$f"; then
    echo "FAIL inc $f"; fail=1
  fi
done
for f in $SRC; do
  mkdir -p "$DST/src/$(dirname "$f")"
  if ! curl --ssl-no-revoke -sfL "$BASE/src/$f" -o "$DST/src/$f"; then
    echo "FAIL src $f"; fail=1
  fi
done

curl --ssl-no-revoke -sfL "https://raw.githubusercontent.com/Laster-dev/KerneTile/main/LICENSE" -o "$DST/LICENSE" || { echo "FAIL license"; fail=1; }

echo "---- fetched ----"
find "$DST" -type f -printf "%8s  %p\n" | sort -k2
echo "fail=$fail"
exit $fail
