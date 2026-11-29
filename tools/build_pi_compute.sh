#!/bin/bash
# Incremental rebuild: dynamic compute strategy (CPU-bound Pi) test.
#   native : mforms.cpp (compute_slice field, 2 Pi profiles, GetComputeSlice icall, [ARCH] slice log)
#   managed: Forms.cs (Host.GetComputeSlice extern) + Demo.cs (Leibniz Pi, p key, panel)
set -e
cd /media/sf_NexOS/NexOS
# Shared-dir mtime can lag -> make would silently skip. Touch inside the VM.
touch mforms.cpp
touch csharp/NexOS.Forms/Forms.cs
touch csharp/apps/Shell/Demo.cs
# Delete the shell .mex to FORCE the standalone-app rule to recompile
# Forms.cs + Demo.cs (mtime across the shared mount is unreliable).
rm -f sfs_files/Demo.mex
flock -w 1800 /tmp/nexos_vm.lock make -j2 build/os_v2.img > /tmp/build_pi_compute.log 2>&1
echo BUILD_EXIT=$?
tail -55 /tmp/build_pi_compute.log
