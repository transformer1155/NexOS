#!/usr/bin/env bash
# fetch_ktui.sh -- pull the KTUI subset NexOS needs into third_party/ktui/.
#
# Layering (see docs/KTUI_LAYERS.md):
#   L1 core/      fn.hpp (24B SBO callback), strings.hpp (i18n table)
#   L2 paint/     (NexOS writes its own trimmed PaintContext; upstream kept as reference)
#   L3 tree/      render_node.hpp (intrusive quad-pointer tree)
#   L4 layout/    box_constraints.hpp
#      theme/     theme + color_palette + design_tokens + style_registry + theme_scope
#      pal/       platform_types.hpp (Vec2/Rect/Color aliases -> kernetile::math)
#   L5 widgets/   8 controls, each as <w>_data / <w>_logic / <w>_style
#
# We pull the *upstream* text so the porting diff stays reviewable; the
# freestanding adaptation happens in tools/patch_ktui.py, not here.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DST="$ROOT/third_party/ktui"
RAW="https://raw.githubusercontent.com/Laster-dev/KerneTile/main/KTUI"
WIDGETS="label button vstack hstack textbox checkbox toggle_switch slider"

mkdir -p "$DST"

fetch() {  # fetch <repo-relative-path> <local-relative-path>
    local src="$1" out="$2"
    mkdir -p "$(dirname "$DST/$out")"
    if ! curl --ssl-no-revoke -fsSL "$RAW/$src" -o "$DST/$out"; then
        echo "FAIL $src" >&2
        return 1
    fi
    printf '  %8d  %s\n' "$(stat -c%s "$DST/$out")" "$out"
}

echo "== L1 core =="
fetch include/ktui/core/fn.hpp        core/fn.hpp
fetch include/ktui/core/strings.hpp   core/strings.hpp
fetch include/ktui/core/light_mutex.hpp core/light_mutex.hpp

echo "== L3 tree =="
fetch include/ktui/tree/render_node.hpp tree/render_node.hpp

echo "== L4 layout / theme / pal =="
fetch include/ktui/layout/box_constraints.hpp layout/box_constraints.hpp
fetch include/ktui/layout/flex_types.hpp      layout/flex_types.hpp
fetch include/ktui/theme/theme.hpp           theme/theme.hpp
fetch include/ktui/theme/color_palette.hpp   theme/color_palette.hpp
fetch include/ktui/theme/design_tokens.hpp   theme/design_tokens.hpp
fetch include/ktui/theme/style_registry.hpp  theme/style_registry.hpp
fetch include/ktui/theme/theme_scope.hpp     theme/theme_scope.hpp
fetch include/ktui/pal/platform_types.hpp    pal/platform_types.hpp

echo "== L2 presentation (upstream reference for our trimmed PaintContext) =="
fetch include/ktui/presentation/paint_context.hpp presentation/paint_context.hpp
fetch include/ktui/presentation/text_measure.hpp  presentation/text_measure.hpp

echo "== L3 tree (upstream RenderBox reference) =="
fetch include/ktui/tree/render_box.hpp tree/render_box.hpp

echo "== L5 widgets =="
for w in $WIDGETS; do
    for kind in data logic style; do
        fetch "include/ktui/widgets/$w/${w}_${kind}.hpp" "widgets/$w/${w}_${kind}.hpp"
    done
    for kind in logic style; do
        # not every widget has a logic .cpp (label/hstack/vstack may be header-only)
        if curl --ssl-no-revoke -fsSL -o /dev/null "$RAW/src/widgets/$w/${w}_${kind}.cpp" 2>/dev/null; then
            fetch "src/widgets/$w/${w}_${kind}.cpp" "widgets/$w/${w}_${kind}.cpp"
        fi
    done
done

echo "== base widget header =="
fetch include/ktui/widgets/widget.hpp widgets/widget.hpp

echo "== LICENSE =="
curl --ssl-no-revoke -fsSL "https://raw.githubusercontent.com/Laster-dev/KerneTile/main/LICENSE" \
     -o "$DST/LICENSE" || cp "$ROOT/third_party/kernetile/LICENSE" "$DST/LICENSE"

echo
echo "done: $(find "$DST" -type f | wc -l) files, $(du -sb "$DST" | cut -f1) bytes"
