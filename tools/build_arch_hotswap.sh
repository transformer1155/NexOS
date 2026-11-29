#!/bin/bash
# Incremental rebuild: reconfigurable-architecture hot-swap MVP.
#   native : mforms.cpp (ArchProfile state machine + 2 new icalls + paint validator)
#   managed: Forms.cs (Host.ApplyArch/ArchInfo extern) + Demo.cs (k key, status strip)
set -e
cd /media/sf_NexOS/NexOS
# Shared-dir mtime can lag -> make would silently skip.  Touch native sources
# inside the VM so their .o files are seen as stale.
touch mforms.cpp
touch csharp/NexOS.Forms/Forms.cs
touch csharp/apps/Shell/Demo.cs
# The .mex output already exists and dotnet's mtime is unreliable across the
# shared mount, so delete it to FORCE the standalone-app rule to re-run (this
# recompiles Forms.cs + Demo.cs into a fresh Demo.mex).
rm -f sfs_files/Demo.mex
flock -w 1800 /tmp/nexos_vm.lock make -j2 build/os_v2.img > /tmp/build_arch_hotswap.log 2>&1
echo BUILD_EXIT=$?
tail -50 /tmp/build_arch_hotswap.log
