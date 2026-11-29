#!/bin/bash
# Incremental rebuild after the mh_measure font-alignment fix.
set -e
cd /media/sf_NexOS/NexOS
# Touch inside the VM so make sees a fresh mtime (shared-dir mtime can lag).
touch src/gui/gui_legacy.cpp
flock -w 1800 /tmp/nexos_vm.lock make -j2 build/os_v2.img > /tmp/build_fontfix.log 2>&1
echo BUILD_EXIT=$?
tail -30 /tmp/build_fontfix.log
