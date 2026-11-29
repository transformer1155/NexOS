#!/bin/bash
# Incremental rebuild: font typography upgrade (size ladder + coverage bold).
#   native : gfx_graphics.inc / gfx_draw.inc (draw_char_weighted + draw_text_weighted)
#            mforms.h (text_w slot) / gui_legacy.cpp (mh_text_w thunk + boot assign)
#            mforms.cpp (g_text_w wrapper + TextW icall reg) / clr.cpp (EXT_ICALLS 320)
#   managed: Forms.cs (Gfx.TextW extern) + Demo.cs (Pi panel size ladder)
set -e
cd /media/sf_NexOS/NexOS
# Shared-dir mtime can lag -> make would silently skip. Touch inside the VM.
touch clr.cpp mforms.cpp mforms.h
touch src/gui/gfx_graphics.inc src/gui/gfx_draw.inc src/gui/gui_legacy.cpp
touch csharp/NexOS.Forms/Forms.cs
touch csharp/apps/Shell/Demo.cs
# Delete ALL .mex to FORCE standalone-app rules to recompile (Forms.cs changed).
rm -f sfs_files/*.mex
flock -w 1800 /tmp/nexos_vm.lock make -j2 build/os_v2.img > /tmp/build_text_typography.log 2>&1
echo BUILD_EXIT=$?
tail -55 /tmp/build_text_typography.log
