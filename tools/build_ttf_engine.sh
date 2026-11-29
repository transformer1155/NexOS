#!/bin/bash
# Incremental rebuild: hardened TrueType engine (ttf_render.c) migration.
#   native : ttf_render.c/.h (new, linked into kernel64), Makefile, mforms.h,
#            gui_legacy.cpp (host slot + thunk + boot init), mforms.cpp (icalls)
#   managed: Forms.cs (Gfx.TextTtf / Gfx.TtfStats) + Demo.cs (Pi panel 24/14px)
cd /media/sf_NexOS/NexOS || exit 9
# Shared-dir mtime lags: touch inside the VM so objects are seen as stale.
touch Makefile mforms.cpp mforms.h ttf_render.c ttf_render.h
touch src/gui/gui_legacy.cpp tools/stb/stb_truetype.h
touch csharp/NexOS.Forms/Forms.cs csharp/apps/Shell/Demo.cs
# Force dotnet to rebuild Demo.mex (mtime across the shared mount is unreliable).
rm -f sfs_files/*.mex
flock -w 1800 /tmp/nexos_vm.lock make -j2 build/os_v2.img > /tmp/build_ttf_engine.log 2>&1
rc=$?
echo BUILD_EXIT=$rc
tail -90 /tmp/build_ttf_engine.log
exit $rc
