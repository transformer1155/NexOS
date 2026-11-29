#!/bin/bash
cd /mnt/e/NexOS/NexOS/drivers || exit 1
gcc -no-pie -O0 -w -I. -o /tmp/svmtest64 _svm_test.c driver_loader.c driver_elf.c 2>&1 | head -20
rc=${PIPESTATUS[0]}
echo BUILD_RC=$rc
if [ $rc -eq 0 ]; then
  /tmp/svmtest64 ./svm.drv > /mnt/e/NexOS/NexOS/build/svm/driver_test64.log 2>&1
  echo RUN_RC=$?
  tail -45 /mnt/e/NexOS/NexOS/build/svm/driver_test64.log
fi
