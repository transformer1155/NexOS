#!/bin/bash
# Incremental rebuild: SFS FileSize fix (mforms.cpp) + Explorer list gutter/hit-test.
set -e
cd /media/sf_NexOS/NexOS
# Shared-dir mtime can lag -> make would silently skip.  Touch native source
# inside the VM so the .o is seen as stale.
touch mforms.cpp
# The .mex output already exists and dotnet's mtime is unreliable across the
# shared mount, so delete it to FORCE the standalone-app rule to re-run.
rm -f sfs_files/Explorer.mex
flock -w 1800 /tmp/nexos_vm.lock make -j2 build/os_v2.img > /tmp/build_explorerfix.log 2>&1
echo BUILD_EXIT=$?
tail -40 /tmp/build_explorerfix.log
