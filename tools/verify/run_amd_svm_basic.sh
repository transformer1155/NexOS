#!/bin/bash
cd /mnt/e/NexOS/NexOS || exit 9
mkdir -p build/svm

echo "=== static SVM layer ==="
bash svm/check_svm_static.sh > build/svm/static.log 2>&1
rc1=$?
echo "STATIC_RC=$rc1"
tail -25 build/svm/static.log

echo
echo "=== KVM guest smoke (real hardware virtualisation via /dev/kvm) ==="
bash tools/verify/run_kvm_smoke.sh > build/svm/kvm_smoke.log 2>&1
rc2=$?
echo "KVM_SMOKE_RC=$rc2"
tail -40 build/svm/kvm_smoke.log

exit $((rc1 || rc2))
