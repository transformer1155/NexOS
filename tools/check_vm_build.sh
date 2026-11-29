#!/bin/bash
echo "=== make/dotnet processes in build VM ==="
ps -eo pid,etimes,args | grep -E '[m]ake|[d]otnet|[t]tf_build' | head -20
echo "=== shared image ==="
stat -c '%n %s %y' /media/sf_NexOS/NexOS/build/os_v2.img 2>/dev/null
echo "=== locks ==="
ls -l /tmp/nexos_vm.lock /tmp/build_ttf_engine.log 2>/dev/null
