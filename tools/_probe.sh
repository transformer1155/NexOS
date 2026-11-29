#!/usr/bin/env bash
echo "=== processes matching make or dotnet ==="
ps -eo pid,etimes,comm,args | grep -E 'make|dotnet' | grep -v grep || echo "NONE RUNNING"
echo "=== lock file /tmp/nexos_vm.lock ==="
ls -la /tmp/nexos_vm.lock 2>&1 || echo "no lock file"
echo "=== build flag ==="
ls -la /media/sf_NexOS/NexOS/build/.building 2>&1 || echo "no flag file"
echo "=== build status/pid/heartbeat ==="
ls -la /media/sf_NexOS/NexOS/build/async_build.* 2>&1 || echo "no async_build.* files"
echo "=== image ==="
ls -la /media/sf_NexOS/NexOS/build/os_v2.img 2>&1
