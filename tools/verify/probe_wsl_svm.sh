#!/bin/bash
# Probe WSL2 nested virtualisation exposure for the AMD/SVM path.
echo "=== kernel ==="
uname -a
echo "=== cpu ==="
grep -m1 -E 'vendor_id|model name' /proc/cpuinfo
flags=$(grep -m1 '^flags' /proc/cpuinfo)
for f in svm vmx avx2; do
  if echo "$flags" | grep -qw "$f"; then echo "flag $f = YES"; else echo "flag $f = NO"; fi
done
echo "=== /dev/kvm ==="
ls -l /dev/kvm 2>&1
python3 -c "import os;fd=os.open('/dev/kvm',os.O_RDWR);print('open /dev/kvm OK');os.close(fd)" 2>&1
echo "=== kvm modules ==="
for m in kvm kvm_amd kvm_intel; do
  if grep -q "^$m " /proc/modules; then echo "$m loaded"; else echo "$m NOT loaded"; fi
done
for p in /sys/module/kvm_amd/parameters/nested /sys/module/kvm_intel/parameters/nested; do
  if [ -f "$p" ]; then echo "$p = $(cat "$p")"; fi
done
echo "=== identity ==="
id
sudo -n true 2>/dev/null && echo "sudo -n = YES" || echo "sudo -n = NO"
