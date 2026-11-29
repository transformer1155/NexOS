#!/bin/bash
cd /mnt/e/NexOS/NexOS || exit 9
echo "=== rebuild with final handler ==="
touch .attic64/kernel64.cpp
flock -w 1800 /tmp/nexos_vm.lock make -j2 build/os_v2.img > build/pt_build_wsl.log 2>&1
brc=$?
echo BUILD_EXIT=$brc
[ $brc -ne 0 ] && { tail -30 build/pt_build_wsl.log; exit $brc; }
echo "=== full acceptance run ==="
bash tools/verify/run_pci_passthrough_kvm.sh 2>&1 | tee build/pt/pt_final_acceptance.txt | \
  grep -aE "\[PT\]|PASS:|FAIL:|qemu exit|ACCEPTANCE_RC"
exit ${PIPESTATUS[0]}
