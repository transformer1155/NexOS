#!/bin/bash
set -e
cd /mnt/e/NexOS/NexOS
gcc -Itools/stb tools/ttf_probe_cps.c -o /tmp/ttf_probe_cps -lm
/tmp/ttf_probe_cps
