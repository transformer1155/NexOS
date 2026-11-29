#!/bin/bash
pkill -f 'flock -w 1800 /tmp/nexos_vm.lock make -j2 build/os_v2.img' || true
pkill -f 'make -j2 build/os_v2.img' || true
sleep 2
echo "=== remaining ==="
ps -eo pid,etimes,args | grep -E '[m]ake -j2 build/os_v2.img' | head -10 || true
