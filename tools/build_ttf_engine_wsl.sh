#!/bin/bash
# WSL build entry for the hardened TrueType engine migration.
# Same intent as tools/build_ttf_engine.sh but uses the WSL mount path
# (/mnt/e/NexOS/NexOS) instead of the VirtualBox shared folder path.
cd /mnt/e/NexOS/NexOS || exit 9

echo "=== toolchain ==="
for t in nasm g++ ld objcopy python3 mformat mcopy xorriso dotnet.exe; do
  p=$(command -v "$t" 2>/dev/null)
  echo "$t = ${p:-MISSING}"
done
echo "=== running builds ==="
ps -eo pid,etimes,args | grep -E '[m]ake|[d]otnet' | head -10 || true

# Shared-dir mtime lags: touch sources inside WSL so objects are seen stale.
touch Makefile mforms.cpp mforms.h ttf_render.c ttf_render.h
touch src/gui/gui_legacy.cpp tools/stb/stb_truetype.h
touch csharp/NexOS.Forms/Forms.cs csharp/apps/Shell/Demo.cs
# Force dotnet to rebuild Demo.mex (mtime across the mount is unreliable).
rm -f sfs_files/*.mex

flock -w 1800 /tmp/nexos_vm.lock make -j2 build/os_v2.img > build/ttf_build_wsl.log 2>&1
rc=$?
echo BUILD_EXIT=$rc
tail -120 build/ttf_build_wsl.log
exit $rc
